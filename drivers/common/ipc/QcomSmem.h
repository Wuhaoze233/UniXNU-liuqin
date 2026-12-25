/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Qualcomm SM8475 SMEM v12 Partition-Table & Item Lookup Driver.
 *
 * Pure ISO C11, zero dynamic allocation, zero floating point, freestanding-
 * compatible with Linux host clang/gcc and arm64e-apple-ios27.0 (-mkernel).
 *
 * VERIFIED HARDWARE FACTS (cross-checked against yzddmr6/linux-sm8450-liuqin
 * commit ed0dad5d20d01abae222372e5c9981069311f22f):
 *   - arch/arm64/boot/dts/qcom/sm8450.dtsi (smem: memory@80900000):
 *       * Physical region: 0x80900000 + 0x00200000 (2 MiB, no-map)
 *       * TCSR hwspinlock: <&tcsr_mutex 3> (tcsr_mutex @ 0x01F40000)
 *       * remoteproc_adsp_glink qcom,remote-pid = <2> (SMEM_HOST_ADSP)
 *   - drivers/soc/qcom/smem.c:
 *       * SMEM v12 (SMEM_GLOBAL_PART_VERSION = 12 in header->version[7] >> 16)
 *       * Partition table ($TOC, version 1) at (region_size - 4096)
 *       * Partition header ($PRT), private entry canary 0xA5A5, info magic SIII
 *   - drivers/rpmsg/qcom_glink_smem.c:
 *       * Item 478: SMEM_GLINK_NATIVE_XPRT_DESCRIPTOR (32 bytes)
 *       * Item 479: SMEM_GLINK_NATIVE_XPRT_FIFO_0     (APPS->ADSP TX FIFO)
 *       * Item 480: SMEM_GLINK_NATIVE_XPRT_FIFO_1     (ADSP->APPS RX FIFO)
 */
#ifndef QCOM_SMEM_H
#define QCOM_SMEM_H

#include <stddef.h>
#include <stdint.h>
#ifndef __cplusplus
#include <stdbool.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * SM8475 / SMEM v12 Hardware & On-Wire Layout Constants
 * ========================================================================= */

#define QCOM_SMEM_SM8475_PHYS_BASE              0x80900000ULL
#define QCOM_SMEM_SM8475_SIZE                   0x00200000u   /* 2 MiB */
#define QCOM_SMEM_TCSR_MUTEX_BASE               0x01F40000ULL
#define QCOM_SMEM_TCSR_MUTEX_ID                 3u

#define QCOM_SMEM_MASTER_SBL_VERSION_INDEX      7u
#define QCOM_SMEM_GLOBAL_HEAP_VERSION           11u
#define QCOM_SMEM_GLOBAL_PART_VERSION           12u
#define QCOM_SMEM_PTABLE_VERSION                1u
#define QCOM_SMEM_PTABLE_SIZE                   4096u
#define QCOM_SMEM_MIN_REGION_SIZE               8192u
#define QCOM_SMEM_DEFAULT_ITEM_COUNT            512u
#define QCOM_SMEM_HOST_COUNT                    25u

/* Wire structure sizes (verified from drivers/soc/qcom/smem.c) */
#define QCOM_SMEM_HDR_VERSION_OFF               64u           /* proc_comm[4] = 64 B */
#define QCOM_SMEM_HDR_INITIALIZED_OFF           192u          /* 64 + 32*4 */
#define QCOM_SMEM_HDR_FREE_OFF                  196u
#define QCOM_SMEM_HDR_AVAILABLE_OFF             200u
#define QCOM_SMEM_HDR_RESERVED_OFF              204u
#define QCOM_SMEM_PTABLE_HDR_BYTES              32u
#define QCOM_SMEM_PTABLE_ENTRY_BYTES            48u
#define QCOM_SMEM_INFO_BYTES                    18u
#define QCOM_SMEM_PART_HDR_BYTES                32u
#define QCOM_SMEM_PRIV_ENTRY_BYTES              16u

/* Little-endian 4-byte ASCII magics & canary */
#define QCOM_SMEM_PTABLE_MAGIC_LE               0x434F5424u   /* "$TOC" */
#define QCOM_SMEM_PART_MAGIC_LE                 0x54525024u   /* "$PRT" */
#define QCOM_SMEM_INFO_MAGIC_LE                 0x49494953u   /* "SIII" */
#define QCOM_SMEM_PRIVATE_CANARY                0xA5A5u

/* SMEM Host IDs (smem.c + sm8450.dtsi remote-pid) */
#define QCOM_SMEM_HOST_APPS                     0u
#define QCOM_SMEM_HOST_MPSS                     1u
#define QCOM_SMEM_HOST_ADSP                     2u            /* remoteproc_adsp_glink */
#define QCOM_SMEM_HOST_SLPI                     3u
#define QCOM_SMEM_HOST_CDSP                     5u
#define QCOM_SMEM_HOST_GLOBAL                   0xFFFEu
#define QCOM_SMEM_HOST_ANY                      0xFFFFu

/* GLINK SMEM Native Transport Item IDs (qcom_glink_smem.c) */
#define QCOM_SMEM_GLINK_NATIVE_XPRT_DESCRIPTOR  478u
#define QCOM_SMEM_GLINK_NATIVE_XPRT_FIFO_0      479u
#define QCOM_SMEM_GLINK_NATIVE_XPRT_FIFO_1      480u
#define QCOM_SMEM_GLINK_DESC_BYTES              32u
#define QCOM_SMEM_GLINK_MIN_FIFO_BYTES          64u
#define QCOM_SMEM_GLINK_DEFAULT_FIFO_BYTES      16384u

typedef enum {
    QCOM_SMEM_OK                  =  0,
    QCOM_SMEM_ERR_NULL            = -1,
    QCOM_SMEM_ERR_TOO_SMALL       = -2,
    QCOM_SMEM_ERR_NOT_INITIALIZED = -3,
    QCOM_SMEM_ERR_BAD_VERSION     = -4,
    QCOM_SMEM_ERR_BAD_PTABLE      = -5,
    QCOM_SMEM_ERR_BAD_PARTITION   = -6,
    QCOM_SMEM_ERR_BAD_CANARY      = -7,
    QCOM_SMEM_ERR_OVERFLOW        = -8,
    QCOM_SMEM_ERR_NOT_FOUND       = -9,
    QCOM_SMEM_ERR_NO_SPACE        = -10,
    QCOM_SMEM_ERR_EXISTS          = -11,
    QCOM_SMEM_ERR_BAD_ARG         = -12,
} QcomSmemStatus;

typedef struct {
    uint8_t *base;
    size_t size;
    uint64_t phys_base;
    uint32_t sbl_version;
    uint32_t item_count;
    uint32_t num_partitions;
    bool initialized;
} QcomSmemRegion;

typedef struct {
    uint8_t *base;
    size_t size;
    uint32_t offset_in_smem;
    uint32_t cacheline;
    uint16_t host0;
    uint16_t host1;
} QcomSmemPartition;

typedef struct {
    uint8_t *data;
    size_t size;
    uint32_t offset_in_partition;
    uint16_t item_id;
    bool cached;
} QcomSmemItem;

typedef struct {
    QcomSmemPartition partition;
    uint8_t *desc_ptr;
    size_t desc_size;
    uint8_t *fifo0_ptr;
    size_t fifo0_size;
    uint8_t *fifo1_ptr;
    size_t fifo1_size;
} QcomSmemGlinkXprt;

/* Validates an SMEM v12 memory buffer (SBL header + $TOC + optional SIII info). */
int qcom_smem_init(QcomSmemRegion *smem, void *virt_base, size_t size, uint64_t phys_base);

/* Locates and validates the SMEM partition shared by (local_host, remote_host).
 * Pass (QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL) for the v12 global partition. */
int qcom_smem_find_partition(
    const QcomSmemRegion *smem,
    uint16_t local_host,
    uint16_t remote_host,
    QcomSmemPartition *out_part
);

/* Looks up item_id inside a validated partition (walks uncached list, then cached list). */
int qcom_smem_partition_get_item(
    const QcomSmemPartition *part,
    uint16_t item_id,
    QcomSmemItem *out_item
);

/* Looks up item_id for (local_host, remote_host); falls back to global partition
 * when remote_host == QCOM_SMEM_HOST_ANY or no private partition exists. */
int qcom_smem_get_item(
    const QcomSmemRegion *smem,
    uint16_t local_host,
    uint16_t remote_host,
    uint16_t item_id,
    QcomSmemItem *out_item
);

/* Allocates an 8-byte-aligned uncached item inside a validated partition (caller holds lock). */
int qcom_smem_alloc_item(
    const QcomSmemPartition *part,
    uint16_t item_id,
    size_t size,
    QcomSmemItem *out_item
);

/* Resolves GLINK SMEM transport items 478 (descriptor), 479 (FIFO_0), and 480 (FIFO_1)
 * in the (local_host, remote_host) partition with full size/alignment/non-overlap checks. */
int qcom_smem_find_glink_xprt(
    const QcomSmemRegion *smem,
    uint16_t local_host,
    uint16_t remote_host,
    QcomSmemGlinkXprt *out_xprt
);

#ifdef __cplusplus
}
#endif

#endif /* QCOM_SMEM_H */
