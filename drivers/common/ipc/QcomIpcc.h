/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Qualcomm SM8475 / SM8450 IPCC (Inter-Processor Communication Controller)
 * register-level doorbell & interrupt controller driver.
 *
 * Pure ISO C11, zero dynamic allocation, zero floating point, freestanding-
 * compatible with Linux host clang/gcc and arm64e-apple-ios27.0 (-mkernel).
 *
 * VERIFIED HARDWARE FACTS (cross-checked against yzddmr6/linux-sm8450-liuqin
 * commit ed0dad5d20d01abae222372e5c9981069311f22f):
 *   - arch/arm64/boot/dts/qcom/sm8450.dtsi (ipcc: mailbox@ed18000):
 *       * MPROC APSS frame physical base: 0x0ED18000, size 0x1000
 *       * Summary IRQ: GIC_SPI 229, IRQ_TYPE_LEVEL_HIGH (GIC INTID 261)
 *       * remoteproc_adsp_glink uses:
 *           mboxes = <&ipcc IPCC_CLIENT_LPASS IPCC_MPROC_SIGNAL_GLINK_QMP>
 *           interrupts-extended = <&ipcc IPCC_CLIENT_LPASS IPCC_MPROC_SIGNAL_GLINK_QMP ...>
 *     (Note: 0x00400000 in memory-map.json is the top-level IPC_ROUTER_TOP window;
 *      the SM8450/SM8475 HLOS MPROC IPCC register frame is 0x0ED18000.)
 *   - drivers/mailbox/qcom-ipcc.c:
 *       * IPCC_REG_CONFIG              = 0x08 (BIT(0) CLEAR_ON_RECV_RD)
 *       * IPCC_REG_SEND_ID             = 0x0C
 *       * IPCC_REG_RECV_ID             = 0x10 (0xFFFFFFFF = no pending IRQ)
 *       * IPCC_REG_RECV_SIGNAL_ENABLE  = 0x14
 *       * IPCC_REG_RECV_SIGNAL_DISABLE = 0x18
 *       * IPCC_REG_RECV_SIGNAL_CLEAR   = 0x1C
 *       * IPCC_REG_CLIENT_CLEAR        = 0x38
 *       * Register value encoding: (client_id << 16) | (signal_id & 0xFFFF)
 *   - include/dt-bindings/mailbox/qcom-ipcc.h:
 *       * MPROC signals: GLINK_QMP=0, TZ=1, SMP2P=2, PING=3
 *       * Client IDs: AOP=0, TZ=1, MPSS=2, LPASS=3, SLPI=4, CDSP=6, APSS=8
 */
#ifndef QCOM_IPCC_H
#define QCOM_IPCC_H

#include <stddef.h>
#include <stdint.h>
#ifndef __cplusplus
#include <stdbool.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * SM8475 / SM8450 DTS-Verified IPCC Hardware Constants
 * ========================================================================= */

#define QCOM_IPCC_SM8475_MPROC_BASE         0x0ED18000ULL
#define QCOM_IPCC_SM8475_MMIO_SIZE          0x00001000u
#define QCOM_IPCC_SM8475_GIC_SPI            229u
#define QCOM_IPCC_SM8475_GIC_INTID          (QCOM_IPCC_SM8475_GIC_SPI + 32u)

/* IPCC MPROC frame register offsets (drivers/mailbox/qcom-ipcc.c) */
#define QCOM_IPCC_REG_CONFIG                0x08u
#define QCOM_IPCC_REG_SEND_ID               0x0Cu
#define QCOM_IPCC_REG_RECV_ID               0x10u
#define QCOM_IPCC_REG_RECV_SIGNAL_ENABLE    0x14u
#define QCOM_IPCC_REG_RECV_SIGNAL_DISABLE   0x18u
#define QCOM_IPCC_REG_RECV_SIGNAL_CLEAR     0x1Cu
#define QCOM_IPCC_REG_CLIENT_CLEAR          0x38u

/* Register bitfields */
#define QCOM_IPCC_CLEAR_ON_RECV_RD          (1u << 0)
#define QCOM_IPCC_SIGNAL_ID_MASK            0x0000FFFFu
#define QCOM_IPCC_CLIENT_ID_MASK            0xFFFF0000u
#define QCOM_IPCC_CLIENT_ID_SHIFT           16u
#define QCOM_IPCC_NO_PENDING_IRQ            0xFFFFFFFFu

/* MPROC protocol signal IDs (include/dt-bindings/mailbox/qcom-ipcc.h) */
#define QCOM_IPCC_MPROC_SIGNAL_GLINK_QMP    0u
#define QCOM_IPCC_MPROC_SIGNAL_TZ           1u
#define QCOM_IPCC_MPROC_SIGNAL_SMP2P        2u
#define QCOM_IPCC_MPROC_SIGNAL_PING         3u

/* IPCC client IDs (include/dt-bindings/mailbox/qcom-ipcc.h) */
#define QCOM_IPCC_CLIENT_AOP                0u
#define QCOM_IPCC_CLIENT_TZ                 1u
#define QCOM_IPCC_CLIENT_MPSS               2u
#define QCOM_IPCC_CLIENT_LPASS              3u  /* ADSP / LPASS */
#define QCOM_IPCC_CLIENT_SLPI               4u
#define QCOM_IPCC_CLIENT_SDC                5u
#define QCOM_IPCC_CLIENT_CDSP               6u
#define QCOM_IPCC_CLIENT_NPU                7u
#define QCOM_IPCC_CLIENT_APSS               8u  /* Application Processor */
#define QCOM_IPCC_CLIENT_GPU                9u
#define QCOM_IPCC_CLIENT_CVP                10u
#define QCOM_IPCC_CLIENT_CAM                11u
#define QCOM_IPCC_CLIENT_VPU                12u
#define QCOM_IPCC_CLIENT_PCIE0              13u
#define QCOM_IPCC_CLIENT_PCIE1              14u
#define QCOM_IPCC_CLIENT_PCIE2              15u
#define QCOM_IPCC_CLIENT_SPSS               16u
#define QCOM_IPCC_CLIENT_NSP1               18u
#define QCOM_IPCC_CLIENT_TME                23u
#define QCOM_IPCC_CLIENT_WPSS               24u
#define QCOM_IPCC_CLIENT_GPDSP0             31u
#define QCOM_IPCC_CLIENT_GPDSP1             32u

typedef enum {
    QCOM_IPCC_OK          =  0,
    QCOM_IPCC_ERR_NULL    = -1,
    QCOM_IPCC_ERR_UNINIT  = -2,
    QCOM_IPCC_ERR_BAD_ARG = -3,
} QcomIpccStatus;

typedef struct {
    uint32_t (*read32)(void *ctx, uint32_t offset);
    void (*write32)(void *ctx, uint32_t offset, uint32_t value);
    void *ctx;
} QcomIpccIo;

typedef struct {
    QcomIpccIo io;
    uint64_t phys_base;
    uint32_t send_count;
    uint32_t recv_count;
    uint32_t clear_count;
    bool initialized;
} QcomIpcc;

typedef void (*QcomIpccRecvCallback)(void *ctx, uint16_t client_id, uint16_t signal_id);

static inline uint32_t qcom_ipcc_encode_id(uint16_t client_id, uint16_t signal_id)
{
    return (((uint32_t)client_id << QCOM_IPCC_CLIENT_ID_SHIFT) & QCOM_IPCC_CLIENT_ID_MASK) |
           ((uint32_t)signal_id & QCOM_IPCC_SIGNAL_ID_MASK);
}

static inline uint16_t qcom_ipcc_decode_client(uint32_t hwirq)
{
    return (uint16_t)((hwirq & QCOM_IPCC_CLIENT_ID_MASK) >> QCOM_IPCC_CLIENT_ID_SHIFT);
}

static inline uint16_t qcom_ipcc_decode_signal(uint32_t hwirq)
{
    return (uint16_t)(hwirq & QCOM_IPCC_SIGNAL_ID_MASK);
}

/* Initializes IPCC context and disables CLEAR_ON_RECV_RD if boot firmware left it set. */
int qcom_ipcc_init(QcomIpcc *ipcc, const QcomIpccIo *io, uint64_t phys_base);

/* Triggers an outbound doorbell to (client_id, signal_id) via SEND_ID (0x0C). */
int qcom_ipcc_send(QcomIpcc *ipcc, uint16_t client_id, uint16_t signal_id);

/* Unmasks inbound signal (client_id, signal_id) via RECV_SIGNAL_ENABLE (0x14). */
int qcom_ipcc_enable_signal(QcomIpcc *ipcc, uint16_t client_id, uint16_t signal_id);

/* Masks inbound signal (client_id, signal_id) via RECV_SIGNAL_DISABLE (0x18). */
int qcom_ipcc_disable_signal(QcomIpcc *ipcc, uint16_t client_id, uint16_t signal_id);

/* Explicitly clears a pending inbound signal via RECV_SIGNAL_CLEAR (0x1C). */
int qcom_ipcc_clear_signal(QcomIpcc *ipcc, uint16_t client_id, uint16_t signal_id);

/* Pops one pending inbound IRQ from RECV_ID (0x10).
 * Returns:
 *   1 if an IRQ was pending (decoded into *out_client_id / *out_signal_id;
 *     cleared via RECV_SIGNAL_CLEAR if auto_clear is true),
 *   0 if RECV_ID returned QCOM_IPCC_NO_PENDING_IRQ (0xFFFFFFFF),
 *   negative QcomIpccStatus on error. */
int qcom_ipcc_pop_recv(
    QcomIpcc *ipcc,
    uint16_t *out_client_id,
    uint16_t *out_signal_id,
    bool auto_clear
);

/* Drains up to max_events pending IRQs, clearing each before invoking cb.
 * Returns number of IRQs dispatched (>= 0), or negative QcomIpccStatus. */
int qcom_ipcc_drain_recv(
    QcomIpcc *ipcc,
    QcomIpccRecvCallback cb,
    void *cb_ctx,
    uint32_t max_events
);

#ifdef __cplusplus
}
#endif

#endif /* QCOM_IPCC_H */
