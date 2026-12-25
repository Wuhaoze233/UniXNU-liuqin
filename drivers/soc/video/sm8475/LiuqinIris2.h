/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Xiaomi Pad 6 Pro (liuqin, Qualcomm SM8475 / Snapdragon 8+ Gen 1, cape)
 * Phase 5 Iris2 / VPU2 Hardware Video Codec (VideoToolbox) Kernel Driver ABI.
 *
 * Pure ISO C11 interface:
 *   - Zero dynamic memory allocation
 *   - Zero floating-point arithmetic
 *   - Zero static mutable .data/.bss in LiuqinIris2.c
 *   - Compatible with Linux host toolchains (-Wall -Wextra -Werror) and
 *     Apple arm64e-apple-ios27.0 (-mkernel -Werror)
 *
 * Hardware constants, registers, UBWC 4.0 geometry, and HFI v6 wire formats
 * cross-checked against:
 *   - yzddmr6/linux-sm8450-liuqin @ ed0dad5d20d01abae222372e5c9981069311f22f:
 *       * arch/arm64/boot/dts/qcom/sm8450.dtsi (iris: video-codec@aa00000,
 *         videocc: clock-controller@aaf0000, video_mem: memory@85700000)
 *       * arch/arm64/boot/dts/qcom/sm8475.dtsi (qcom,sm8475-videocc)
 *       * arch/arm64/boot/dts/qcom/sm8475-xiaomi-liuqin.dts (&iris okay)
 *       * drivers/media/platform/qcom/iris/{iris_platform_gen2.c,
 *         iris_vpu_register_defines.h, iris_vpu_common.c, iris_vpu3x.c,
 *         iris_hfi_queue.h, iris_hfi_queue.c, iris_hfi_gen1_defines.h,
 *         iris_hfi_gen2_defines.h, iris_buffer.c}
 *       * drivers/media/platform/qcom/venus/{hfi_venus_io.h, hfi_cmds.h,
 *         hfi_msgs.h, hfi_helper.h, hfi_platform_v6.c, hfi_plat_bufs_v6.c}
 *   - boards/liuqin/board.toml & boards/liuqin/memory-map.json
 *   - drivers/soc/gpu/turnip_metal/LiuqinTurnipAbi.h (UBWC 4.0 alignment)
 */

#ifndef LIUQIN_IRIS2_H
#define LIUQIN_IRIS2_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * SM8475 / Xiaomi Pad 6 Pro (liuqin) Iris2 / VPU2 Hardware Constants
 * ========================================================================= */

#define LIUQIN_IRIS2_MMIO_BASE              0x0AA00000ULL /* video-codec@aa00000 */
#define LIUQIN_IRIS2_MMIO_SIZE              0x000F0000ULL /* 960 KiB MMIO aperture */
#define LIUQIN_IRIS2_VIDEOCC_BASE           0x0AAF0000ULL /* clock-controller@aaf0000 */
#define LIUQIN_IRIS2_VIDEOCC_SIZE           0x00010000ULL /* 64 KiB videocc aperture */
#define LIUQIN_IRIS2_GIC_SPI                174u          /* GIC_SPI 174 LEVEL_HIGH */
#define LIUQIN_IRIS2_GIC_INTID              206u          /* SPI 174 + 32 */

/* TrustZone PIL & Reserved Memory Carveout (sm8450.dtsi + memory-map.json) */
#define LIUQIN_IRIS2_PAS_ID                 9u            /* IRIS_PAS_ID / VENUS_PAS_ID */
#define LIUQIN_IRIS2_FW_PATH                "qcom/vpu/vpu20_4v.mbn"
#define LIUQIN_IRIS2_VIDEO_MEM_BASE         0x85700000ULL /* video_mem: memory@85700000 */
#define LIUQIN_IRIS2_VIDEO_MEM_SIZE         0x00700000ULL /* 7 MiB no-map carveout */
#define LIUQIN_IRIS2_VIDEO_MEM_MIN_SIZE     0x00600000ULL /* 6 MiB minimum firmware slot */
#define LIUQIN_IRIS2_PIL_WINDOW_BASE        0x85200000ULL /* HyperOS 3 PIL Reserved base */
#define LIUQIN_IRIS2_PIL_WINDOW_SIZE        0x1C200000ULL /* HyperOS 3 PIL Reserved size */

/* apps_smmu Stream IDs & DMA / TZ Content-Protection Aperture */
#define LIUQIN_IRIS2_SMMU_BASE              0x15000000ULL /* apps_smmu */
#define LIUQIN_IRIS2_SMMU_PAGE_SIZE         4096u
#define LIUQIN_IRIS2_SMMU_PAGE_MASK         4095ULL
#define LIUQIN_IRIS2_SMMU_SID_NONSEC        0x2180u       /* <&apps_smmu 0x2180 0x400> */
#define LIUQIN_IRIS2_SMMU_SID_CP            0x2187u       /* <&apps_smmu 0x2187 0x400> */
#define LIUQIN_IRIS2_SMMU_SMR_MASK          0x0400u       /* Matches LiuqinTurnipAbi.h */
#define LIUQIN_IRIS2_DMA_MASK               0xDFFFFFFFULL /* 0xe0000000 - 1 */
#define LIUQIN_IRIS2_IOVA_BASE              0x01000000ULL /* tz_cp_config.cp_nonpixel_start */
#define LIUQIN_IRIS2_IOVA_LIMIT             0xE0000000ULL /* Exclusive 32-bit VPU IOVA cap */
#define LIUQIN_IRIS2_TZ_CP_START            0x00000000ULL
#define LIUQIN_IRIS2_TZ_CP_SIZE             0x25800000ULL
#define LIUQIN_IRIS2_TZ_CP_NONPIX_START     0x01000000ULL
#define LIUQIN_IRIS2_TZ_CP_NONPIX_SIZE      0x24800000ULL

/* SM8475 Iris2 OPP Clocks & Core Architecture (sm8450.dtsi + iris_platform_gen2.c) */
#define LIUQIN_IRIS2_NUM_VPP_PIPES          4u
#define LIUQIN_IRIS2_OPP_HZ_SVS             240000000u    /* 240 MHz */
#define LIUQIN_IRIS2_OPP_HZ_SVS_MED         338000000u    /* 338 MHz */
#define LIUQIN_IRIS2_OPP_HZ_SVS_L1          366000000u    /* 366 MHz */
#define LIUQIN_IRIS2_OPP_HZ_NOM             444000000u    /* 444 MHz */
#define LIUQIN_IRIS2_MB_CYCLES_VPP_DEC      200u          /* sm8450_data.inst_caps */
#define LIUQIN_IRIS2_MB_CYCLES_VPP_ENC      675u          /* hfi_platform_v6.c */
#define LIUQIN_IRIS2_MB_CYCLES_FW           326389u       /* sm8450_data.inst_caps */
#define LIUQIN_IRIS2_MB_CYCLES_FW_VPP       44156u        /* sm8450_data.inst_caps */
#define LIUQIN_IRIS2_VIDEO_ARCH_OX          1u            /* HFI_VIDEO_ARCH_OX */
#define LIUQIN_IRIS2_VIDEO_ARCH_LX          1u            /* HFI_VIDEO_ARCH_LX */
#define LIUQIN_IRIS2_HW_RESPONSE_TIMEOUT_MS 1000u
#define LIUQIN_IRIS2_DEFAULT_WATCHDOG_NS    2000000000ULL /* 2.0 s watchdog */

/* UBWC 4.0 Parameters (aligned with LiuqinTurnipAbi.h & ubwc_config_sm8550) */
#define LIUQIN_IRIS2_UBWC_VERSION           4u
#define LIUQIN_IRIS2_UBWC_MAX_CHANNELS      8u
#define LIUQIN_IRIS2_UBWC_MAL_LENGTH        32u
#define LIUQIN_IRIS2_UBWC_HIGHEST_BANK_BIT  16u
#define LIUQIN_IRIS2_UBWC_BANK_SWZL_L1      0u
#define LIUQIN_IRIS2_UBWC_BANK_SWZL_L2      1u
#define LIUQIN_IRIS2_UBWC_BANK_SWZL_L3      1u
#define LIUQIN_IRIS2_UBWC_SWIZZLE           6u            /* LVL2 | LVL3 */
#define LIUQIN_IRIS2_UBWC_MACROTILE_MODE    1u            /* 8-channel */
#define LIUQIN_IRIS2_UBWC_BANK_SPREADING    1u
#define LIUQIN_IRIS2_UBWC_META_PITCH_ALIGN  64u
#define LIUQIN_IRIS2_UBWC_META_H_ALIGN      16u
#define LIUQIN_IRIS2_PLANE_ALIGN            4096u

/* Video Surface Tile & Stride Alignments (iris_buffer.c + hfi_plat_bufs_v6.c) */
#define LIUQIN_IRIS2_NV12_STRIDE_ALIGN      128u
#define LIUQIN_IRIS2_NV12_Y_SCANLINE_ALIGN  32u
#define LIUQIN_IRIS2_NV12_UV_SCANLINE_ALIGN 16u
#define LIUQIN_IRIS2_QC08C_UV_SCANLINE_ALIGN 32u
#define LIUQIN_IRIS2_NV12_UBWC_Y_TILE_W     32u
#define LIUQIN_IRIS2_NV12_UBWC_Y_TILE_H     8u
#define LIUQIN_IRIS2_NV12_UBWC_UV_TILE_W    16u           /* 16 UV pairs = 32 B */
#define LIUQIN_IRIS2_NV12_UBWC_UV_TILE_H    8u
#define LIUQIN_IRIS2_P010_STRIDE_ALIGN      256u
#define LIUQIN_IRIS2_TP10_LAL_TILE10        192u          /* 192 px * 4/3 B = 256 B */
#define LIUQIN_IRIS2_TP10_STRIDE_ALIGN      256u
#define LIUQIN_IRIS2_TP10_UBWC_Y_TILE_W     48u           /* 48 px = 64 B */
#define LIUQIN_IRIS2_TP10_UBWC_Y_TILE_H     4u
#define LIUQIN_IRIS2_TP10_UBWC_UV_TILE_W    24u           /* 24 UV pairs = 64 B */
#define LIUQIN_IRIS2_TP10_UBWC_UV_TILE_H    4u

/* Xiaomi Pad 6 Pro Panel Geometry & Iris2 Codec Capabilities */
#define LIUQIN_IRIS2_PANEL_LANDSCAPE_W      2880u
#define LIUQIN_IRIS2_PANEL_LANDSCAPE_H      1800u
#define LIUQIN_IRIS2_DEC_MIN_W              96u
#define LIUQIN_IRIS2_DEC_MIN_H              96u
#define LIUQIN_IRIS2_ENC_MIN_W              128u
#define LIUQIN_IRIS2_ENC_MIN_H              128u
#define LIUQIN_IRIS2_DEC_MAX_W              8192u
#define LIUQIN_IRIS2_DEC_MAX_H              8192u
#define LIUQIN_IRIS2_ENC_MAX_W              4096u
#define LIUQIN_IRIS2_ENC_MAX_H              2160u
#define LIUQIN_IRIS2_DEC_MAX_MBPF           138240u       /* (8192 * 4320) / 256 */
#define LIUQIN_IRIS2_ENC_MAX_MBPF           34560u        /* (4096 * 2160) / 256 */
#define LIUQIN_IRIS2_CORE_MAX_MBPF          276480u       /* 2 * 138240 (sm8450_data) */
#define LIUQIN_IRIS2_DEC_MAX_MBPS           4147200u      /* 8K@30 / 4K@120 / 4K@60 */
#define LIUQIN_IRIS2_ENC_MAX_MBPS           1036800u      /* 4K DCI @ 30 fps */
#define LIUQIN_IRIS2_CORE_MAX_MBPS          7833600u      /* hfi_platform_v6.c */
#define LIUQIN_IRIS2_DEC_MAX_FPS            240u
#define LIUQIN_IRIS2_ENC_MAX_FPS            120u

/* Driver static capacities (zero dynamic allocation) */
#define LIUQIN_IRIS2_MAX_SESSIONS           8u
#define LIUQIN_IRIS2_FW_VERSION_LEN         128u
#define LIUQIN_IRIS2_MAX_PKT_SIZE           1024u         /* IFACEQ_MAX_PKT_SIZE */
#define LIUQIN_IRIS2_MIN_QUEUE_BYTES        256u
#define LIUQIN_IRIS2_MAX_QUEUE_BYTES        1048576u      /* 1 MiB hardware IFACEQ */
#define LIUQIN_IRIS2_SFR_SIZE               4096u         /* 4 KiB SFR buffer */
#define LIUQIN_IRIS2_UC_REGION_ALIGN        1048576u      /* 1 MiB UC_REGION_SIZE align */
#define LIUQIN_IRIS2_MAX_SEQ_PROPS          8u

/* =========================================================================
 * SM8475 Iris2 / VPU2 Register Map (offsets from 0x0AA00000)
 * ========================================================================= */

#define LIUQIN_IRIS2_VCODEC_BASE                    0x00000000u
#define LIUQIN_IRIS2_CPU_BASE                       0x000A0000u
#define LIUQIN_IRIS2_CPU_CS_BASE                    0x000A0000u
#define LIUQIN_IRIS2_CPU_IC_BASE                    0x000A0000u
#define LIUQIN_IRIS2_WRAPPER_BASE                   0x000B0000u
#define LIUQIN_IRIS2_WRAPPER_TZ_BASE                0x000C0000u
#define LIUQIN_IRIS2_AON_WRAPPER_BASE               0x000E0000u

/* VCODEC sub-block */
#define LIUQIN_IRIS2_REG_VCODEC_SS_IDLE_STATUS0     (LIUQIN_IRIS2_VCODEC_BASE + 0x0070u)

/* CPU_CS / CPU_IC registers */
#define LIUQIN_IRIS2_REG_CPU_CS_A2HSOFTINTCLR       (LIUQIN_IRIS2_CPU_CS_BASE + 0x001Cu)
#define LIUQIN_IRIS2_REG_CTRL_INIT                  (LIUQIN_IRIS2_CPU_CS_BASE + 0x0048u)
#define LIUQIN_IRIS2_REG_CTRL_STATUS                (LIUQIN_IRIS2_CPU_CS_BASE + 0x004Cu)
#define LIUQIN_IRIS2_REG_QTBL_INFO                  (LIUQIN_IRIS2_CPU_CS_BASE + 0x0050u)
#define LIUQIN_IRIS2_REG_QTBL_ADDR                  (LIUQIN_IRIS2_CPU_CS_BASE + 0x0054u)
#define LIUQIN_IRIS2_REG_CPU_CS_SCIACMDARG3         (LIUQIN_IRIS2_CPU_CS_BASE + 0x0058u)
#define LIUQIN_IRIS2_REG_SFR_ADDR                   (LIUQIN_IRIS2_CPU_CS_BASE + 0x005Cu)
#define LIUQIN_IRIS2_REG_MMAP_ADDR                  (LIUQIN_IRIS2_CPU_CS_BASE + 0x0060u)
#define LIUQIN_IRIS2_REG_UC_REGION_ADDR             (LIUQIN_IRIS2_CPU_CS_BASE + 0x0064u)
#define LIUQIN_IRIS2_REG_UC_REGION_SIZE             (LIUQIN_IRIS2_CPU_CS_BASE + 0x0068u)
#define LIUQIN_IRIS2_REG_CPU_CS_H2XSOFTINTEN        (LIUQIN_IRIS2_CPU_CS_BASE + 0x0148u)
#define LIUQIN_IRIS2_REG_CPU_IC_SOFTINT             (LIUQIN_IRIS2_CPU_IC_BASE + 0x0150u)
#define LIUQIN_IRIS2_REG_CPU_CS_AHB_BRIDGE_RESET    (LIUQIN_IRIS2_CPU_CS_BASE + 0x0160u)
#define LIUQIN_IRIS2_REG_CPU_CS_X2RPMH              (LIUQIN_IRIS2_CPU_CS_BASE + 0x0168u)

/* WRAPPER registers */
#define LIUQIN_IRIS2_REG_WRAPPER_HW_VERSION         (LIUQIN_IRIS2_WRAPPER_BASE + 0x0000u)
#define LIUQIN_IRIS2_REG_WRAPPER_CLOCK_CONFIG       (LIUQIN_IRIS2_WRAPPER_BASE + 0x0004u)
#define LIUQIN_IRIS2_REG_WRAPPER_INTR_STATUS        (LIUQIN_IRIS2_WRAPPER_BASE + 0x000Cu)
#define LIUQIN_IRIS2_REG_WRAPPER_INTR_MASK          (LIUQIN_IRIS2_WRAPPER_BASE + 0x0010u)
#define LIUQIN_IRIS2_REG_WRAPPER_DBG_LPI_CTRL       (LIUQIN_IRIS2_WRAPPER_BASE + 0x0054u)
#define LIUQIN_IRIS2_REG_WRAPPER_DBG_LPI_STATUS     (LIUQIN_IRIS2_WRAPPER_BASE + 0x0058u)
#define LIUQIN_IRIS2_REG_WRAPPER_CPU_NOC_LPI_CTRL   (LIUQIN_IRIS2_WRAPPER_BASE + 0x005Cu)
#define LIUQIN_IRIS2_REG_WRAPPER_CPU_NOC_LPI_STATUS (LIUQIN_IRIS2_WRAPPER_BASE + 0x0060u)
#define LIUQIN_IRIS2_REG_WRAPPER_CORE_PWR_STATUS    (LIUQIN_IRIS2_WRAPPER_BASE + 0x0080u)
#define LIUQIN_IRIS2_REG_WRAPPER_CORE_PWR_CTRL      (LIUQIN_IRIS2_WRAPPER_BASE + 0x0084u)
#define LIUQIN_IRIS2_REG_WRAPPER_PRESET_SM8450      (LIUQIN_IRIS2_WRAPPER_BASE + 0x0088u)

/* WRAPPER_TZ registers */
#define LIUQIN_IRIS2_REG_WRAPPER_TZ_CPU_STATUS      (LIUQIN_IRIS2_WRAPPER_TZ_BASE + 0x0010u)
#define LIUQIN_IRIS2_REG_WRAPPER_TZ_CTL_AXI_CLK     (LIUQIN_IRIS2_WRAPPER_TZ_BASE + 0x0014u)
#define LIUQIN_IRIS2_REG_WRAPPER_TZ_QNS4PDX_RESET   (LIUQIN_IRIS2_WRAPPER_TZ_BASE + 0x0018u)
#define LIUQIN_IRIS2_REG_WRAPPER_TZ_XTSS_SW_RESET   (LIUQIN_IRIS2_WRAPPER_TZ_BASE + 0x1000u)

/* AON_WRAPPER registers */
#define LIUQIN_IRIS2_REG_AON_MVP_NOC_LPI_CTRL       (LIUQIN_IRIS2_AON_WRAPPER_BASE + 0x0000u)
#define LIUQIN_IRIS2_REG_AON_MVP_NOC_LPI_STATUS     (LIUQIN_IRIS2_AON_WRAPPER_BASE + 0x0004u)

/* Register bit masks */
#define LIUQIN_IRIS2_CLEAR_XTENSA2HOST_INTR         (1u << 0)
#define LIUQIN_IRIS2_CTRL_INIT_START                (1u << 0)
#define LIUQIN_IRIS2_CTRL_STATUS_INIT_DONE          (1u << 0)
#define LIUQIN_IRIS2_CTRL_STATUS_ERROR_MASK         0x000000FEu
#define LIUQIN_IRIS2_CTRL_STATUS_ERR_UC_REGION      0x00000004u
#define LIUQIN_IRIS2_CTRL_STATUS_PC_READY           0x00000100u
#define LIUQIN_IRIS2_CTRL_STATUS_IDLE_MSG           0x40000000u
#define LIUQIN_IRIS2_QTBL_ENABLE                    (1u << 0)
#define LIUQIN_IRIS2_HOST2XTENSA_INTR_ENABLE        (1u << 0)
#define LIUQIN_IRIS2_CPU_IC_SOFTINT_H2A_BIT         (1u << 0)
#define LIUQIN_IRIS2_X2RPMH_MSK_TENSILICA           (1u << 0)
#define LIUQIN_IRIS2_X2RPMH_MSK_CORE_PWR_ON         (1u << 1)
#define LIUQIN_IRIS2_INTR_A2H_BIT                   (1u << 2)
#define LIUQIN_IRIS2_INTR_A2HWD_BIT                 (1u << 3)
#define LIUQIN_IRIS2_CORE_BRIDGE_SW_RESET           (1u << 0)
#define LIUQIN_IRIS2_CORE_BRIDGE_HW_RESET_DIS       (1u << 1)
#define LIUQIN_IRIS2_TZ_CPU_WFI_BIT                 (1u << 0)
#define LIUQIN_IRIS2_TZ_CTL_AXI_CLK_HALT            (1u << 0)
#define LIUQIN_IRIS2_TZ_CTL_CLK_HALT                (1u << 1)
#define LIUQIN_IRIS2_TZ_RESET_HIGH                  (1u << 0)
#define LIUQIN_IRIS2_LPI_REQ_POWER_DOWN             (1u << 0)
#define LIUQIN_IRIS2_LPI_STATUS_DONE                (1u << 0)

/* =========================================================================
 * HFI v6 Protocol Constants (venus/hfi_cmds.h + hfi_msgs.h + iris_hfi_gen1)
 * ========================================================================= */

#define LIUQIN_HFI_IFACEQ_DFLT_QHDR                 0x0101u
#define LIUQIN_HFI_ERR_NONE                         0x00000000u

/* Session domains */
#define LIUQIN_HFI_SESSION_TYPE_ENC                 1u
#define LIUQIN_HFI_SESSION_TYPE_DEC                 2u

/* Video codec masks */
#define LIUQIN_HFI_VIDEO_CODEC_H264                 0x00000002u
#define LIUQIN_HFI_VIDEO_CODEC_HEVC                 0x00002000u
#define LIUQIN_HFI_VIDEO_CODEC_VP9                  0x00004000u

/* Color format IDs */
#define LIUQIN_HFI_COLOR_FMT_NV12                   0x00000002u
#define LIUQIN_HFI_COLOR_FMT_P010                   0x00004003u
#define LIUQIN_HFI_COLOR_FMT_NV12_UBWC              0x00008002u
#define LIUQIN_HFI_COLOR_FMT_TP10_UBWC              0x0000C002u

/* HFI v6 Command Packet IDs */
#define LIUQIN_HFI_CMD_SYS_INIT                     0x00010001u
#define LIUQIN_HFI_CMD_SYS_PC_PREP                  0x00010002u
#define LIUQIN_HFI_CMD_SYS_SET_PROPERTY             0x00010005u
#define LIUQIN_HFI_CMD_SYS_GET_PROPERTY             0x00010006u
#define LIUQIN_HFI_CMD_SYS_SESSION_INIT             0x00010007u
#define LIUQIN_HFI_CMD_SYS_SESSION_END              0x00010008u
#define LIUQIN_HFI_CMD_SESSION_SET_PROPERTY         0x00011001u
#define LIUQIN_HFI_CMD_SESSION_SET_BUFFERS          0x00011002u
#define LIUQIN_HFI_CMD_SESSION_LOAD_RESOURCES       0x00211001u
#define LIUQIN_HFI_CMD_SESSION_START                0x00211002u
#define LIUQIN_HFI_CMD_SESSION_STOP                 0x00211003u
#define LIUQIN_HFI_CMD_SESSION_EMPTY_BUFFER         0x00211004u
#define LIUQIN_HFI_CMD_SESSION_FILL_BUFFER          0x00211005u
#define LIUQIN_HFI_CMD_SESSION_FLUSH                0x00211008u
#define LIUQIN_HFI_CMD_SESSION_RELEASE_BUFFERS      0x0021100Bu
#define LIUQIN_HFI_CMD_SESSION_RELEASE_RESOURCES    0x0021100Cu
#define LIUQIN_HFI_CMD_SESSION_CONTINUE             0x0021100Du

/* HFI v6 Message / Response Packet IDs */
#define LIUQIN_HFI_MSG_SYS_INIT                     0x00020001u
#define LIUQIN_HFI_MSG_SYS_PC_PREP                  0x00020002u
#define LIUQIN_HFI_MSG_SYS_DEBUG                    0x00020004u
#define LIUQIN_HFI_MSG_SYS_SESSION_INIT             0x00020006u
#define LIUQIN_HFI_MSG_SYS_SESSION_END              0x00020007u
#define LIUQIN_HFI_MSG_SYS_IDLE                     0x00020008u
#define LIUQIN_HFI_MSG_SYS_PROPERTY_INFO            0x0002000Au
#define LIUQIN_HFI_MSG_EVENT_NOTIFY                 0x00021001u
#define LIUQIN_HFI_MSG_SESSION_LOAD_RESOURCES       0x00221001u
#define LIUQIN_HFI_MSG_SESSION_START                0x00221002u
#define LIUQIN_HFI_MSG_SESSION_STOP                 0x00221003u
#define LIUQIN_HFI_MSG_SESSION_FLUSH                0x00221006u
#define LIUQIN_HFI_MSG_SESSION_EMPTY_BUFFER         0x00221007u
#define LIUQIN_HFI_MSG_SESSION_FILL_BUFFER          0x00221008u
#define LIUQIN_HFI_MSG_SESSION_PROPERTY_INFO        0x00221009u
#define LIUQIN_HFI_MSG_SESSION_RELEASE_RESOURCES    0x0022100Au
#define LIUQIN_HFI_MSG_SESSION_RELEASE_BUFFERS      0x0022100Cu

/* HFI v6 Properties */
#define LIUQIN_HFI_PROP_SYS_CODEC_PWR_PLANE_CTRL    0x00000005u
#define LIUQIN_HFI_PROP_SYS_IMAGE_VERSION           0x00000006u
#define LIUQIN_HFI_PROP_SYS_UBWC_CONFIG             0x00000008u
#define LIUQIN_HFI_PROP_PARAM_FRAME_SIZE            0x00001001u
#define LIUQIN_HFI_PROP_PARAM_UNCOMPRESSED_FMT      0x00001003u
#define LIUQIN_HFI_PROP_PARAM_PROFILE_LEVEL         0x00001005u
#define LIUQIN_HFI_PROP_PARAM_WORK_MODE             0x00001015u
#define LIUQIN_HFI_PROP_PARAM_WORK_ROUTE            0x00001017u
#define LIUQIN_HFI_PROP_PARAM_BUF_COUNT_ACTUAL      0x00201001u
#define LIUQIN_HFI_PROP_PARAM_BUF_SIZE_ACTUAL       0x0020100Cu
#define LIUQIN_HFI_PROP_PARAM_VDEC_PIXEL_BITDEPTH   0x01003007u
#define LIUQIN_HFI_PROP_PARAM_VDEC_PIC_STRUCT       0x01003009u
#define LIUQIN_HFI_PROP_PARAM_VDEC_COLOUR_SPACE     0x0100300Au
#define LIUQIN_HFI_PROP_PARAM_VDEC_DPB_COUNTS       0x0120300Eu
#define LIUQIN_HFI_INDEX_EXTRADATA_INPUT_CROP       0x0700000Eu

/* HFI v6 Event IDs & Sequence Change Sub-types */
#define LIUQIN_HFI_EVENT_SYS_ERROR                  0x00000001u
#define LIUQIN_HFI_EVENT_SESSION_ERROR              0x00000002u
#define LIUQIN_HFI_EVENT_SEQ_CHANGED_SUFFICIENT     0x01000001u
#define LIUQIN_HFI_EVENT_SEQ_CHANGED_INSUFFICIENT   0x01000002u
#define LIUQIN_HFI_EVENT_SESSION_SEQ_CHANGED        0x01000003u

/* HFI v6 Buffer Types, Flush Types, and Flags */
#define LIUQIN_HFI_BUFFER_INPUT                     0x00000001u
#define LIUQIN_HFI_BUFFER_OUTPUT                    0x00000002u
#define LIUQIN_HFI_BUFFER_OUTPUT2                   0x00000003u

#define LIUQIN_HFI_FLUSH_INPUT                      0x01000001u
#define LIUQIN_HFI_FLUSH_OUTPUT                     0x01000002u
#define LIUQIN_HFI_FLUSH_OUTPUT2                    0x01000003u
#define LIUQIN_HFI_FLUSH_ALL                        0x01000004u

#define LIUQIN_HFI_BUF_FLAG_EOS                     0x00000001u
#define LIUQIN_HFI_BUF_FLAG_DATACORRUPT             0x00000008u
#define LIUQIN_HFI_BUF_FLAG_ENDOFFRAME              0x00000010u
#define LIUQIN_HFI_BUF_FLAG_SYNCFRAME               0x00000020u
#define LIUQIN_HFI_BUF_FLAG_CODECCONFIG             0x00000080u
#define LIUQIN_HFI_BUF_FLAG_TIMESTAMPINVALID        0x00000100u
#define LIUQIN_HFI_BUF_FLAG_DROP_FRAME              0x20000000u

/* Reference HFI Gen2 (vpu20_4v.mbn LX) command IDs for SM8450/SM8475 cross-check */
#define LIUQIN_HFI_GEN2_CMD_INIT                    0x01000001u
#define LIUQIN_HFI_GEN2_CMD_POWER_COLLAPSE          0x01000002u
#define LIUQIN_HFI_GEN2_CMD_OPEN                    0x01000003u
#define LIUQIN_HFI_GEN2_CMD_CLOSE                   0x01000004u
#define LIUQIN_HFI_GEN2_CMD_START                   0x01000005u
#define LIUQIN_HFI_GEN2_CMD_STOP                    0x01000006u
#define LIUQIN_HFI_GEN2_CMD_DRAIN                   0x01000007u
#define LIUQIN_HFI_GEN2_CMD_RESUME                  0x01000008u
#define LIUQIN_HFI_GEN2_CMD_BUFFER                  0x01000009u

/* =========================================================================
 * Status Codes & Enumerations
 * ========================================================================= */

typedef enum LiuqinIris2Status {
    LIUQIN_IRIS2_OK                   = 0,
    LIUQIN_IRIS2_ERR_INVALID_ARG      = -1,
    LIUQIN_IRIS2_ERR_BOUNDS           = -2,
    LIUQIN_IRIS2_ERR_UNALIGNED        = -3,
    LIUQIN_IRIS2_ERR_IOVA             = -4,
    LIUQIN_IRIS2_ERR_OVERLAP          = -5,
    LIUQIN_IRIS2_ERR_UNSUPPORTED      = -6,
    LIUQIN_IRIS2_ERR_CAPS_EXCEEDED    = -7,
    LIUQIN_IRIS2_ERR_BAD_FIRMWARE     = -8,
    LIUQIN_IRIS2_ERR_MMIO             = -9,
    LIUQIN_IRIS2_ERR_UC_REGION        = -10,
    LIUQIN_IRIS2_ERR_FW_BOOT          = -11,
    LIUQIN_IRIS2_ERR_TIMEOUT          = -12,
    LIUQIN_IRIS2_ERR_QUEUE_FULL       = -13,
    LIUQIN_IRIS2_ERR_QUEUE_EMPTY      = -14,
    LIUQIN_IRIS2_ERR_QUEUE_CORRUPT    = -15,
    LIUQIN_IRIS2_ERR_BAD_PACKET       = -16,
    LIUQIN_IRIS2_ERR_STATE            = -17,
    LIUQIN_IRIS2_ERR_MAX_SESSIONS     = -18,
    LIUQIN_IRIS2_ERR_NO_SESSION       = -19,
    LIUQIN_IRIS2_ERR_SYS_ERROR        = -20,
    LIUQIN_IRIS2_ERR_WATCHDOG         = -21,
    LIUQIN_IRIS2_ERR_NO_MEM           = -22
} LiuqinIris2Status;

typedef enum LiuqinIris2QueueId {
    LIUQIN_IRIS2_Q_CMD   = 0u, /* CPU -> VPU command queue */
    LIUQIN_IRIS2_Q_MSG   = 1u, /* VPU -> CPU response/event queue */
    LIUQIN_IRIS2_Q_DBG   = 2u, /* VPU -> CPU debug queue */
    LIUQIN_IRIS2_Q_COUNT = 3u
} LiuqinIris2QueueId;

typedef enum LiuqinIris2Domain {
    LIUQIN_IRIS2_DOMAIN_DECODE = 1u,
    LIUQIN_IRIS2_DOMAIN_ENCODE = 2u
} LiuqinIris2Domain;

typedef enum LiuqinIris2Codec {
    LIUQIN_IRIS2_CODEC_NONE       = 0u,
    LIUQIN_IRIS2_CODEC_H264       = 1u,
    LIUQIN_IRIS2_CODEC_HEVC       = 2u,
    LIUQIN_IRIS2_CODEC_HEVC_10BIT = 3u,
    LIUQIN_IRIS2_CODEC_VP9        = 4u
} LiuqinIris2Codec;

typedef enum LiuqinIris2PixelFormat {
    LIUQIN_IRIS2_PIXFMT_NONE      = 0u,
    LIUQIN_IRIS2_PIXFMT_NV12      = 1u, /* 8-bit 4:2:0 linear */
    LIUQIN_IRIS2_PIXFMT_NV12_UBWC = 2u, /* 8-bit 4:2:0 UBWC 4.0 (QC08C) */
    LIUQIN_IRIS2_PIXFMT_P010      = 3u, /* 10-bit 4:2:0 linear (2 B/sample) */
    LIUQIN_IRIS2_PIXFMT_TP10_UBWC = 4u  /* 10-bit 4:2:0 UBWC 4.0 (QC10C) */
} LiuqinIris2PixelFormat;

typedef enum LiuqinIris2CoreState {
    LIUQIN_IRIS2_CORE_UNINIT          = 0u,
    LIUQIN_IRIS2_CORE_BOOTED          = 1u,
    LIUQIN_IRIS2_CORE_READY           = 2u,
    LIUQIN_IRIS2_CORE_POWER_COLLAPSED = 3u,
    LIUQIN_IRIS2_CORE_SYS_ERROR       = 4u,
    LIUQIN_IRIS2_CORE_RECOVERING      = 5u
} LiuqinIris2CoreState;

typedef enum LiuqinIris2SessionState {
    LIUQIN_IRIS2_SESS_CLOSED   = 0u,
    LIUQIN_IRIS2_SESS_OPEN     = 1u,
    LIUQIN_IRIS2_SESS_LOADED   = 2u,
    LIUQIN_IRIS2_SESS_RUNNING  = 3u,
    LIUQIN_IRIS2_SESS_DRAINING = 4u,
    LIUQIN_IRIS2_SESS_STOPPED  = 5u,
    LIUQIN_IRIS2_SESS_ERROR    = 6u
} LiuqinIris2SessionState;

/* =========================================================================
 * MMIO Callback Interface & Hardware / Firmware Configuration
 * ========================================================================= */

typedef struct LiuqinIris2MmioIo {
    int  (*read32)(void *ctx, uint32_t offset, uint32_t *out_val);
    int  (*write32)(void *ctx, uint32_t offset, uint32_t val);
    void (*delay_us)(void *ctx, uint32_t us);
    void *ctx;
} LiuqinIris2MmioIo;

typedef struct LiuqinIris2HwConfig {
    uint64_t mmio_base;
    uint64_t mmio_size;
    uint32_t pas_id;
    uint64_t carveout_base;
    uint64_t carveout_size;
    uint32_t fw_image_size;
    uint16_t smmu_sid_nonsec;
    uint16_t smmu_sid_cp;
    uint16_t smmu_smr_mask;
    uint64_t iova_base;
    uint64_t iova_limit;
    uint64_t qtbl_iova;
    uint64_t sfr_iova;
} LiuqinIris2HwConfig;

void liuqin_iris2_default_hw_config(LiuqinIris2HwConfig *out_cfg);

LiuqinIris2Status liuqin_iris2_validate_hw_config(const LiuqinIris2HwConfig *cfg);

LiuqinIris2Status liuqin_iris2_validate_firmware_image(const uint8_t *fw_bytes,
                                                       size_t fw_len,
                                                       uint64_t carveout_size);

LiuqinIris2Status liuqin_iris2_hw_setup_ifaceq_and_boot(const LiuqinIris2MmioIo *io,
                                                        const LiuqinIris2HwConfig *cfg,
                                                        uint32_t total_queue_bytes,
                                                        uint32_t max_poll_iters,
                                                        uint32_t *out_hw_version,
                                                        uint32_t *out_ctrl_status);

LiuqinIris2Status liuqin_iris2_hw_ring_doorbell(const LiuqinIris2MmioIo *io);

LiuqinIris2Status liuqin_iris2_hw_service_irq(const LiuqinIris2MmioIo *io,
                                              uint32_t *out_intr_status,
                                              bool *out_watchdog);

LiuqinIris2Status liuqin_iris2_hw_power_collapse_prep(const LiuqinIris2MmioIo *io,
                                                      uint32_t max_poll_iters);

LiuqinIris2Status liuqin_iris2_hw_soft_reset(const LiuqinIris2MmioIo *io,
                                             uint32_t max_poll_iters);

/* =========================================================================
 * HFI v6 Shared-Memory Queue Table (IFACEQ: 456 B header + 3 rings)
 * ========================================================================= */

typedef struct LiuqinIris2QueueHeader {
    uint32_t status;        /* 0x1 active, 0x0 inactive */
    uint32_t start_addr;    /* 32-bit VPU IOVA of queue backing ring */
    uint16_t queue_type;    /* 0=CMD, 1=MSG, 2=DBG */
    uint16_t header_type;   /* 0x0101 (IFACEQ_DFLT_QHDR) */
    uint32_t q_size;        /* Queue size in 32-bit words */
    uint32_t pkt_size;      /* 0 = variable packet size */
    uint32_t pkt_drop_cnt;
    uint32_t rx_wm;
    uint32_t tx_wm;
    uint32_t rx_req;
    uint32_t tx_req;
    uint32_t rx_irq_status;
    uint32_t tx_irq_status;
    uint32_t read_idx;      /* Consumer index in 32-bit words */
    uint32_t write_idx;     /* Producer index in 32-bit words */
} LiuqinIris2QueueHeader;

typedef struct LiuqinIris2QueueTableHeader {
    uint32_t               version;
    uint32_t               size;         /* 456 bytes */
    uint32_t               qhdr0_offset; /* 288 bytes */
    uint32_t               qhdr_size;    /* 56 bytes */
    uint32_t               num_q;        /* 3 */
    uint32_t               num_active_q; /* 3 */
    uint64_t               device_addr;
    char                   name[256];
    LiuqinIris2QueueHeader q_hdr[LIUQIN_IRIS2_Q_COUNT];
} LiuqinIris2QueueTableHeader;

typedef struct LiuqinIris2QueueInfo {
    LiuqinIris2QueueHeader *qhdr;
    uint8_t                *ring_cpu;
    uint64_t                ring_iova;
    uint32_t                ring_bytes;
    uint64_t                packets_written;
    uint64_t                packets_read;
    uint64_t                wrap_count;
} LiuqinIris2QueueInfo;

typedef struct LiuqinIris2IfaceQueues {
    LiuqinIris2QueueTableHeader *qtbl;
    uint8_t                     *backing_cpu;
    size_t                       backing_bytes;
    uint64_t                     qtbl_iova;
    uint32_t                     per_queue_bytes;
    uint32_t                     total_mapped_bytes;
    LiuqinIris2QueueInfo         q[LIUQIN_IRIS2_Q_COUNT];
    bool                         initialized;
} LiuqinIris2IfaceQueues;

size_t liuqin_iris2_ifaceq_required_bytes(uint32_t per_queue_bytes);

LiuqinIris2Status liuqin_iris2_ifaceq_init(LiuqinIris2IfaceQueues *ifq,
                                           void *backing_mem,
                                           size_t backing_bytes,
                                           uint64_t qtbl_iova,
                                           uint32_t per_queue_bytes);

void liuqin_iris2_ifaceq_reset(LiuqinIris2IfaceQueues *ifq);

LiuqinIris2Status liuqin_iris2_ifaceq_used_bytes(const LiuqinIris2IfaceQueues *ifq,
                                                 LiuqinIris2QueueId qid,
                                                 uint32_t *out_used);

LiuqinIris2Status liuqin_iris2_ifaceq_free_bytes(const LiuqinIris2IfaceQueues *ifq,
                                                 LiuqinIris2QueueId qid,
                                                 uint32_t *out_free);

LiuqinIris2Status liuqin_iris2_ifaceq_write(LiuqinIris2IfaceQueues *ifq,
                                            LiuqinIris2QueueId qid,
                                            const uint8_t *pkt,
                                            uint32_t pkt_bytes);

LiuqinIris2Status liuqin_iris2_ifaceq_read(LiuqinIris2IfaceQueues *ifq,
                                           LiuqinIris2QueueId qid,
                                           uint8_t *out_pkt,
                                           uint32_t out_cap,
                                           uint32_t *out_bytes);

/* =========================================================================
 * HFI v6 Packet Structures & Codec API
 * ========================================================================= */

typedef struct LiuqinIris2BufferCmd {
    uint32_t session_id;
    uint64_t iova;
    uint64_t extradata_iova;
    uint32_t alloc_len;
    uint32_t filled_len;
    uint32_t offset;
    uint32_t tag;
    uint32_t flags;
    uint32_t stream_id;
    uint64_t timestamp_ns;
    bool     uncompressed; /* true for encode input EMPTY_BUFFER */
} LiuqinIris2BufferCmd;

typedef struct LiuqinIris2BufferDone {
    uint32_t session_id;
    uint32_t error_type;
    uint64_t iova;
    uint64_t extradata_iova;
    uint32_t alloc_len;
    uint32_t filled_len;
    uint32_t offset;
    uint32_t tag;
    uint32_t flags;
    uint32_t picture_type;
    uint32_t frame_width;
    uint32_t frame_height;
    uint64_t timestamp_ns;
    bool     compressed;
} LiuqinIris2BufferDone;

typedef struct LiuqinIris2SeqChangeInfo {
    bool     sufficient_buffers;
    uint32_t width;
    uint32_t height;
    uint32_t bit_depth;      /* 8 or 10 */
    uint32_t dpb_min_count;
    uint32_t profile;
    uint32_t level;
    uint32_t colour_space;
    uint32_t crop_left;
    uint32_t crop_top;
    uint32_t crop_width;
    uint32_t crop_height;
    bool     has_frame_size;
    bool     has_bit_depth;
    bool     has_dpb_count;
    bool     has_crop;
} LiuqinIris2SeqChangeInfo;

typedef struct LiuqinIris2EventNotify {
    uint32_t                 session_id;
    uint32_t                 event_id;
    uint32_t                 event_data1;
    uint32_t                 event_data2;
    LiuqinIris2SeqChangeInfo seq;
} LiuqinIris2EventNotify;

typedef struct LiuqinIris2HfiDecodedPacket {
    uint32_t pkt_type;
    uint32_t pkt_size;
    uint32_t session_id;
    uint32_t error_type;
    union {
        struct {
            uint32_t arch_type;
            uint32_t num_properties;
        } sys_init;
        struct {
            uint32_t property_id;
            char     fw_version[LIUQIN_IRIS2_FW_VERSION_LEN];
        } sys_prop;
        struct {
            uint32_t session_domain;
            uint32_t session_codec;
            uint32_t num_properties;
        } session_init;
        struct {
            uint32_t property_id;
            uint32_t word_count;
            uint32_t words[8];
        } session_prop;
        struct {
            uint32_t flush_type;
        } flush;
        LiuqinIris2BufferCmd  buf_cmd;
        LiuqinIris2BufferDone buf_done;
        LiuqinIris2EventNotify event;
        struct {
            uint32_t msg_type;
            uint32_t msg_size;
            uint64_t timestamp_ns;
            char     text[128];
        } dbg;
    } u;
} LiuqinIris2HfiDecodedPacket;

/* HFI v6 Command Encoders */
LiuqinIris2Status liuqin_iris2_hfi_encode_sys_init(uint32_t arch_type,
                                                   uint8_t *out, size_t cap,
                                                   uint32_t *out_len);

LiuqinIris2Status liuqin_iris2_hfi_encode_sys_image_version_req(uint8_t *out, size_t cap,
                                                                uint32_t *out_len);

LiuqinIris2Status liuqin_iris2_hfi_encode_sys_pc_prep(uint8_t *out, size_t cap,
                                                      uint32_t *out_len);

LiuqinIris2Status liuqin_iris2_hfi_encode_session_init(uint32_t session_id,
                                                       LiuqinIris2Domain domain,
                                                       LiuqinIris2Codec codec,
                                                       uint8_t *out, size_t cap,
                                                       uint32_t *out_len);

LiuqinIris2Status liuqin_iris2_hfi_encode_session_cmd(uint32_t pkt_type,
                                                      uint32_t session_id,
                                                      uint8_t *out, size_t cap,
                                                      uint32_t *out_len);

LiuqinIris2Status liuqin_iris2_hfi_encode_session_set_property(uint32_t session_id,
                                                               uint32_t property_id,
                                                               const uint32_t *words,
                                                               uint32_t word_count,
                                                               uint8_t *out, size_t cap,
                                                               uint32_t *out_len);

LiuqinIris2Status liuqin_iris2_hfi_encode_session_flush(uint32_t session_id,
                                                        uint32_t flush_type,
                                                        uint8_t *out, size_t cap,
                                                        uint32_t *out_len);

LiuqinIris2Status liuqin_iris2_hfi_encode_empty_buffer(const LiuqinIris2BufferCmd *cmd,
                                                       uint8_t *out, size_t cap,
                                                       uint32_t *out_len);

LiuqinIris2Status liuqin_iris2_hfi_encode_fill_buffer(const LiuqinIris2BufferCmd *cmd,
                                                      uint8_t *out, size_t cap,
                                                      uint32_t *out_len);

/* HFI v6 Response / Event Encoders (for firmware simulator & loopback testing) */
LiuqinIris2Status liuqin_iris2_hfi_encode_msg_sys_init_done(uint32_t error_type,
                                                            uint8_t *out, size_t cap,
                                                            uint32_t *out_len);

LiuqinIris2Status liuqin_iris2_hfi_encode_msg_image_version(const char *fw_version,
                                                            uint8_t *out, size_t cap,
                                                            uint32_t *out_len);

LiuqinIris2Status liuqin_iris2_hfi_encode_msg_sys_pc_prep_done(uint32_t error_type,
                                                               uint8_t *out, size_t cap,
                                                               uint32_t *out_len);

LiuqinIris2Status liuqin_iris2_hfi_encode_msg_session_done(uint32_t msg_type,
                                                           uint32_t session_id,
                                                           uint32_t error_type,
                                                           uint32_t extra_word,
                                                           bool has_extra_word,
                                                           uint8_t *out, size_t cap,
                                                           uint32_t *out_len);

LiuqinIris2Status liuqin_iris2_hfi_encode_msg_empty_buf_done(const LiuqinIris2BufferDone *done,
                                                             uint8_t *out, size_t cap,
                                                             uint32_t *out_len);

LiuqinIris2Status liuqin_iris2_hfi_encode_msg_fill_buf_done(const LiuqinIris2BufferDone *done,
                                                            uint8_t *out, size_t cap,
                                                            uint32_t *out_len);

LiuqinIris2Status liuqin_iris2_hfi_encode_msg_event_notify(const LiuqinIris2EventNotify *evt,
                                                           uint8_t *out, size_t cap,
                                                           uint32_t *out_len);

LiuqinIris2Status liuqin_iris2_hfi_encode_msg_sys_debug(uint32_t msg_type,
                                                        uint64_t timestamp_ns,
                                                        const char *text,
                                                        uint8_t *out, size_t cap,
                                                        uint32_t *out_len);

/* Strict HFI v6 Packet Decoder */
LiuqinIris2Status liuqin_iris2_hfi_decode_packet(const uint8_t *pkt,
                                                 size_t pkt_len,
                                                 LiuqinIris2HfiDecodedPacket *out_dec);

/* =========================================================================
 * Video Surface & UBWC 4.0 Plane Layout + Hardware Capability Validator
 * ========================================================================= */

typedef struct LiuqinIris2SurfaceLayout {
    LiuqinIris2PixelFormat format;
    uint32_t               hfi_color_format;
    uint32_t               width;
    uint32_t               height;
    uint32_t               bit_depth;          /* 8 or 10 */
    bool                   is_ubwc;
    uint32_t               y_tile_w;           /* 32 (NV12-UBWC), 48 (TP10-UBWC), 0 (linear) */
    uint32_t               y_tile_h;           /* 8 (NV12-UBWC), 4 (TP10-UBWC), 0 (linear) */
    uint32_t               uv_tile_w;          /* 16 (NV12-UBWC), 24 (TP10-UBWC), 0 (linear) */
    uint32_t               uv_tile_h;          /* 8 (NV12-UBWC), 4 (TP10-UBWC), 0 (linear) */
    uint32_t               y_stride_bytes;     /* 128 B (NV12/QC08C) or 256 B (P010/TP10) */
    uint32_t               y_scanlines;        /* 32-row aligned */
    uint32_t               uv_stride_bytes;    /* 128 B or 256 B */
    uint32_t               uv_scanlines;       /* 16-row (linear) or 32-row (UBWC) */
    uint32_t               y_meta_stride;      /* 64 B aligned (0 if linear) */
    uint32_t               y_meta_scanlines;   /* 16-row aligned (0 if linear) */
    uint32_t               uv_meta_stride;     /* 64 B aligned (0 if linear) */
    uint32_t               uv_meta_scanlines;  /* 16-row aligned (0 if linear) */
    uint64_t               y_meta_offset;      /* 4 KiB aligned */
    uint64_t               y_meta_size;        /* 4 KiB aligned */
    uint64_t               y_plane_offset;     /* 4 KiB aligned */
    uint64_t               y_plane_size;       /* 4 KiB aligned */
    uint64_t               uv_meta_offset;     /* 4 KiB aligned */
    uint64_t               uv_meta_size;       /* 4 KiB aligned */
    uint64_t               uv_plane_offset;    /* 4 KiB aligned */
    uint64_t               uv_plane_size;      /* 4 KiB aligned */
    uint64_t               total_size;         /* 4 KiB aligned total buffer footprint */
    uint32_t               ubwc_version;       /* 4 when is_ubwc else 0 */
    uint32_t               highest_bank_bit;   /* 16 when is_ubwc else 0 */
    uint32_t               ubwc_swizzle;       /* 6 (LVL2|LVL3) when is_ubwc else 0 */
    uint32_t               macrotile_mode;     /* 1 (8-channel) when is_ubwc else 0 */
} LiuqinIris2SurfaceLayout;

typedef struct LiuqinIris2StreamConfig {
    LiuqinIris2Domain      domain;
    LiuqinIris2Codec       codec;
    LiuqinIris2PixelFormat pixel_format;
    uint32_t               width;
    uint32_t               height;
    uint32_t               fps;
    uint32_t               min_output_buffers; /* 0 = default (4 decode / 4 encode) */
} LiuqinIris2StreamConfig;

typedef struct LiuqinIris2CapCheckResult {
    uint32_t mb_width;
    uint32_t mb_height;
    uint32_t mbpf;
    uint32_t mbps;
    uint32_t required_opp_hz;
    uint32_t bitstream_buf_size;
    uint32_t hfi_codec;
    uint32_t hfi_domain;
} LiuqinIris2CapCheckResult;

uint32_t liuqin_iris2_codec_to_hfi(LiuqinIris2Codec codec);
uint32_t liuqin_iris2_pixfmt_to_hfi(LiuqinIris2PixelFormat fmt);
uint32_t liuqin_iris2_select_opp_hz(uint64_t required_hz);

LiuqinIris2Status liuqin_iris2_calc_surface_layout(uint32_t width,
                                                   uint32_t height,
                                                   LiuqinIris2PixelFormat fmt,
                                                   LiuqinIris2SurfaceLayout *out_layout);

LiuqinIris2Status liuqin_iris2_validate_stream_caps(const LiuqinIris2StreamConfig *cfg,
                                                    LiuqinIris2CapCheckResult *out_res);

/* =========================================================================
 * Multi-Session VideoToolbox Core & Lifecycle State Machine
 * ========================================================================= */

typedef struct LiuqinIris2Session {
    bool                    active;
    uint32_t                session_id;
    LiuqinIris2SessionState state;
    LiuqinIris2StreamConfig cfg;
    LiuqinIris2SurfaceLayout layout;
    uint32_t                mbpf;
    uint32_t                mbps;
    uint32_t                required_opp_hz;
    uint32_t                min_output_buffers;
    uint32_t                inflight_inputs;
    uint32_t                inflight_outputs;
    uint64_t                frames_in_done;
    uint64_t                frames_out_done;
    uint64_t                last_activity_ns;
    bool                    reconfig_pending;
    LiuqinIris2SeqChangeInfo pending_seq;
    LiuqinIris2SurfaceLayout pending_layout;
    uint32_t                pending_flush_count;
    uint32_t                last_error;
} LiuqinIris2Session;

typedef struct LiuqinIris2Core {
    LiuqinIris2HwConfig    hw_cfg;
    LiuqinIris2MmioIo      mmio;
    bool                   has_mmio;
    LiuqinIris2IfaceQueues ifq;
    LiuqinIris2CoreState   state;
    uint32_t               hw_version;
    uint32_t               next_session_id;
    uint32_t               active_sessions;
    uint32_t               total_mbpf;
    uint32_t               total_mbps;
    uint32_t               active_opp_hz;
    uint64_t               watchdog_timeout_ns;
    uint64_t               last_cmd_ns;
    uint64_t               last_rsp_ns;
    uint32_t               pending_sys_cmds;
    uint32_t               sys_error_count;
    uint32_t               watchdog_count;
    uint32_t               recovery_epoch;
    uint64_t               total_frames_decoded;
    uint64_t               total_frames_encoded;
    char                   fw_version[LIUQIN_IRIS2_FW_VERSION_LEN];
    LiuqinIris2Session     sessions[LIUQIN_IRIS2_MAX_SESSIONS];
} LiuqinIris2Core;

LiuqinIris2Status liuqin_iris2_core_init(LiuqinIris2Core *core,
                                         const LiuqinIris2HwConfig *hw_cfg,
                                         const LiuqinIris2MmioIo *mmio,
                                         void *ifq_mem,
                                         size_t ifq_mem_bytes,
                                         uint32_t per_queue_bytes,
                                         uint64_t watchdog_timeout_ns);

LiuqinIris2Status liuqin_iris2_core_boot_hw(LiuqinIris2Core *core,
                                            uint32_t max_poll_iters,
                                            uint64_t now_ns);

LiuqinIris2Status liuqin_iris2_core_validate_iova(const LiuqinIris2Core *core,
                                                  uint64_t iova,
                                                  uint32_t byte_len);

LiuqinIris2Status liuqin_iris2_session_open(LiuqinIris2Core *core,
                                            const LiuqinIris2StreamConfig *cfg,
                                            uint64_t now_ns,
                                            uint32_t *out_session_id);

LiuqinIris2Status liuqin_iris2_session_load_resources(LiuqinIris2Core *core,
                                                      uint32_t session_id,
                                                      uint64_t now_ns);

LiuqinIris2Status liuqin_iris2_session_start(LiuqinIris2Core *core,
                                             uint32_t session_id,
                                             uint64_t now_ns);

LiuqinIris2Status liuqin_iris2_session_queue_input(LiuqinIris2Core *core,
                                                   const LiuqinIris2BufferCmd *cmd,
                                                   uint64_t now_ns);

LiuqinIris2Status liuqin_iris2_session_queue_output(LiuqinIris2Core *core,
                                                    const LiuqinIris2BufferCmd *cmd,
                                                    uint64_t now_ns);

LiuqinIris2Status liuqin_iris2_session_flush(LiuqinIris2Core *core,
                                             uint32_t session_id,
                                             uint32_t flush_type,
                                             uint64_t now_ns);

LiuqinIris2Status liuqin_iris2_session_reconfigure(LiuqinIris2Core *core,
                                                   uint32_t session_id,
                                                   uint64_t now_ns);

LiuqinIris2Status liuqin_iris2_session_stop(LiuqinIris2Core *core,
                                            uint32_t session_id,
                                            uint64_t now_ns);

LiuqinIris2Status liuqin_iris2_session_close(LiuqinIris2Core *core,
                                             uint32_t session_id,
                                             uint64_t now_ns);

const LiuqinIris2Session *liuqin_iris2_session_find(const LiuqinIris2Core *core,
                                                    uint32_t session_id);

LiuqinIris2Status liuqin_iris2_core_process_one_msg(LiuqinIris2Core *core,
                                                    uint64_t now_ns,
                                                    LiuqinIris2HfiDecodedPacket *out_pkt);

LiuqinIris2Status liuqin_iris2_core_process_all_msgs(LiuqinIris2Core *core,
                                                     uint64_t now_ns,
                                                     uint32_t *out_count);

LiuqinIris2Status liuqin_iris2_core_handle_irq(LiuqinIris2Core *core,
                                               uint64_t now_ns,
                                               uint32_t *out_msgs_processed,
                                               bool *out_watchdog_tripped);

LiuqinIris2Status liuqin_iris2_core_poll_watchdog(LiuqinIris2Core *core,
                                                  uint64_t now_ns,
                                                  bool *out_tripped);

LiuqinIris2Status liuqin_iris2_core_recover(LiuqinIris2Core *core,
                                            uint32_t max_poll_iters,
                                            uint64_t now_ns);

/* =========================================================================
 * IOKit / Host C++17 VideoToolbox Driver C ABI (LiuqinVideoDriver.cpp)
 * ========================================================================= */

typedef struct LiuqinVideoStatus {
    bool                 initialized;
    uint32_t             pas_id;
    uint64_t             mmio_base;
    uint64_t             video_mem_base;
    uint64_t             video_mem_size;
    uint16_t             smmu_sid_nonsec;
    uint16_t             smmu_sid_cp;
    uint32_t             ubwc_version;
    uint32_t             hw_version;
    LiuqinIris2CoreState core_state;
    uint32_t             active_sessions;
    uint32_t             total_mbpf;
    uint32_t             total_mbps;
    uint32_t             active_opp_hz;
    uint32_t             sys_error_count;
    uint32_t             watchdog_count;
    uint32_t             recovery_epoch;
    uint64_t             total_frames_decoded;
    uint64_t             total_frames_encoded;
    char                 fw_version[LIUQIN_IRIS2_FW_VERSION_LEN];
} LiuqinVideoStatus;

typedef struct LiuqinVideoDriverConfig {
    LiuqinIris2HwConfig hw_cfg;
    LiuqinIris2MmioIo   mmio;
    bool                has_mmio;
    void               *ifq_mem;
    size_t              ifq_mem_bytes;
    uint32_t            per_queue_bytes;
    uint64_t            watchdog_timeout_ns;
} LiuqinVideoDriverConfig;

LiuqinIris2Status liuqin_video_init(const LiuqinVideoDriverConfig *cfg);
void              liuqin_video_shutdown(void);
LiuqinIris2Status liuqin_video_boot_hardware(uint32_t max_poll_iters, uint64_t now_ns);

LiuqinIris2Status liuqin_video_calc_surface(uint32_t width,
                                            uint32_t height,
                                            LiuqinIris2PixelFormat fmt,
                                            LiuqinIris2SurfaceLayout *out_layout);

LiuqinIris2Status liuqin_video_validate_caps(const LiuqinIris2StreamConfig *cfg,
                                             LiuqinIris2CapCheckResult *out_res);

LiuqinIris2Status liuqin_video_session_open(const LiuqinIris2StreamConfig *cfg,
                                            uint64_t now_ns,
                                            uint32_t *out_session_id);

LiuqinIris2Status liuqin_video_session_load(uint32_t session_id, uint64_t now_ns);
LiuqinIris2Status liuqin_video_session_start(uint32_t session_id, uint64_t now_ns);
LiuqinIris2Status liuqin_video_session_queue_input(const LiuqinIris2BufferCmd *cmd, uint64_t now_ns);
LiuqinIris2Status liuqin_video_session_queue_output(const LiuqinIris2BufferCmd *cmd, uint64_t now_ns);
LiuqinIris2Status liuqin_video_session_flush(uint32_t session_id, uint32_t flush_type, uint64_t now_ns);
LiuqinIris2Status liuqin_video_session_reconfigure(uint32_t session_id, uint64_t now_ns);
LiuqinIris2Status liuqin_video_session_stop(uint32_t session_id, uint64_t now_ns);
LiuqinIris2Status liuqin_video_session_close(uint32_t session_id, uint64_t now_ns);

LiuqinIris2Status liuqin_video_process_messages(uint64_t now_ns, uint32_t *out_count);
LiuqinIris2Status liuqin_video_handle_irq(uint64_t now_ns,
                                          uint32_t *out_msgs_processed,
                                          bool *out_watchdog_tripped);
LiuqinIris2Status liuqin_video_poll_watchdog(uint64_t now_ns, bool *out_tripped);
LiuqinIris2Status liuqin_video_recover(uint32_t max_poll_iters, uint64_t now_ns);
LiuqinIris2Status liuqin_video_get_status(LiuqinVideoStatus *out_status);
LiuqinIris2Status liuqin_video_get_session_info(uint32_t session_id,
                                                LiuqinIris2Session *out_session);
LiuqinIris2IfaceQueues *liuqin_video_get_ifaceq_for_test(void);

#ifdef KERNEL
void liuqin_video_start_service(const LiuqinVideoDriverConfig *cfg);
#endif

#ifdef __cplusplus
}
#endif

#endif /* LIUQIN_IRIS2_H */
