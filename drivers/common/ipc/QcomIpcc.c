/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "QcomIpcc.h"

#include <string.h>

static uint32_t ipcc_rd(const QcomIpcc *ipcc, uint32_t off)
{
    return ipcc->io.read32(ipcc->io.ctx, off);
}

static void ipcc_wr(const QcomIpcc *ipcc, uint32_t off, uint32_t val)
{
    ipcc->io.write32(ipcc->io.ctx, off, val);
}

int qcom_ipcc_init(QcomIpcc *ipcc, const QcomIpccIo *io, uint64_t phys_base)
{
    if (!ipcc || !io || !io->read32 || !io->write32) {
        return QCOM_IPCC_ERR_NULL;
    }

    memset(ipcc, 0, sizeof(*ipcc));
    ipcc->io = *io;
    ipcc->phys_base = phys_base ? phys_base : QCOM_IPCC_SM8475_MPROC_BASE;

    /* Match Linux qcom_ipcc_probe(): boot firmware may leave CLEAR_ON_RECV_RD set
     * in IPCC_REG_CONFIG (0x08). Clear it so RECV_ID reads do not race explicit
     * RECV_SIGNAL_CLEAR acknowledgements. */
    uint32_t cfg = ipcc_rd(ipcc, QCOM_IPCC_REG_CONFIG);
    if ((cfg & QCOM_IPCC_CLEAR_ON_RECV_RD) != 0u) {
        cfg &= ~QCOM_IPCC_CLEAR_ON_RECV_RD;
        ipcc_wr(ipcc, QCOM_IPCC_REG_CONFIG, cfg);
    }

    ipcc->initialized = true;
    return QCOM_IPCC_OK;
}

int qcom_ipcc_send(QcomIpcc *ipcc, uint16_t client_id, uint16_t signal_id)
{
    if (!ipcc) return QCOM_IPCC_ERR_NULL;
    if (!ipcc->initialized) return QCOM_IPCC_ERR_UNINIT;

    const uint32_t hwirq = qcom_ipcc_encode_id(client_id, signal_id);
    if (hwirq == QCOM_IPCC_NO_PENDING_IRQ) {
        return QCOM_IPCC_ERR_BAD_ARG;
    }

    ipcc_wr(ipcc, QCOM_IPCC_REG_SEND_ID, hwirq);
    ipcc->send_count++;
    return QCOM_IPCC_OK;
}

int qcom_ipcc_enable_signal(QcomIpcc *ipcc, uint16_t client_id, uint16_t signal_id)
{
    if (!ipcc) return QCOM_IPCC_ERR_NULL;
    if (!ipcc->initialized) return QCOM_IPCC_ERR_UNINIT;

    const uint32_t hwirq = qcom_ipcc_encode_id(client_id, signal_id);
    if (hwirq == QCOM_IPCC_NO_PENDING_IRQ) {
        return QCOM_IPCC_ERR_BAD_ARG;
    }

    ipcc_wr(ipcc, QCOM_IPCC_REG_RECV_SIGNAL_ENABLE, hwirq);
    return QCOM_IPCC_OK;
}

int qcom_ipcc_disable_signal(QcomIpcc *ipcc, uint16_t client_id, uint16_t signal_id)
{
    if (!ipcc) return QCOM_IPCC_ERR_NULL;
    if (!ipcc->initialized) return QCOM_IPCC_ERR_UNINIT;

    const uint32_t hwirq = qcom_ipcc_encode_id(client_id, signal_id);
    if (hwirq == QCOM_IPCC_NO_PENDING_IRQ) {
        return QCOM_IPCC_ERR_BAD_ARG;
    }

    ipcc_wr(ipcc, QCOM_IPCC_REG_RECV_SIGNAL_DISABLE, hwirq);
    return QCOM_IPCC_OK;
}

int qcom_ipcc_clear_signal(QcomIpcc *ipcc, uint16_t client_id, uint16_t signal_id)
{
    if (!ipcc) return QCOM_IPCC_ERR_NULL;
    if (!ipcc->initialized) return QCOM_IPCC_ERR_UNINIT;

    const uint32_t hwirq = qcom_ipcc_encode_id(client_id, signal_id);
    if (hwirq == QCOM_IPCC_NO_PENDING_IRQ) {
        return QCOM_IPCC_ERR_BAD_ARG;
    }

    ipcc_wr(ipcc, QCOM_IPCC_REG_RECV_SIGNAL_CLEAR, hwirq);
    ipcc->clear_count++;
    return QCOM_IPCC_OK;
}

int qcom_ipcc_pop_recv(
    QcomIpcc *ipcc,
    uint16_t *out_client_id,
    uint16_t *out_signal_id,
    bool auto_clear
)
{
    if (!ipcc) return QCOM_IPCC_ERR_NULL;
    if (!ipcc->initialized) return QCOM_IPCC_ERR_UNINIT;

    const uint32_t hwirq = ipcc_rd(ipcc, QCOM_IPCC_REG_RECV_ID);
    if (hwirq == QCOM_IPCC_NO_PENDING_IRQ) {
        return 0;
    }

    if (auto_clear) {
        ipcc_wr(ipcc, QCOM_IPCC_REG_RECV_SIGNAL_CLEAR, hwirq);
        ipcc->clear_count++;
    }

    if (out_client_id) *out_client_id = qcom_ipcc_decode_client(hwirq);
    if (out_signal_id) *out_signal_id = qcom_ipcc_decode_signal(hwirq);
    ipcc->recv_count++;
    return 1;
}

int qcom_ipcc_drain_recv(
    QcomIpcc *ipcc,
    QcomIpccRecvCallback cb,
    void *cb_ctx,
    uint32_t max_events
)
{
    if (!ipcc) return QCOM_IPCC_ERR_NULL;
    if (!ipcc->initialized) return QCOM_IPCC_ERR_UNINIT;
    if (max_events == 0u) return QCOM_IPCC_ERR_BAD_ARG;

    uint32_t handled = 0u;
    while (handled < max_events) {
        uint16_t client_id = 0u;
        uint16_t signal_id = 0u;
        const int popped = qcom_ipcc_pop_recv(ipcc, &client_id, &signal_id, true);
        if (popped < 0) return popped;
        if (popped == 0) break;
        if (cb) {
            cb(cb_ctx, client_id, signal_id);
        }
        handled++;
    }
    return (int)handled;
}
