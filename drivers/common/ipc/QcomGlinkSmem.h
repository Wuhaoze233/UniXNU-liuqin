/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Qualcomm SM8475 GLINK SMEM Circular-FIFO Transport & Native Wire Protocol.
 *
 * Pure ISO C11, zero dynamic allocation, zero floating point, freestanding-
 * compatible with Linux host clang/gcc and arm64e-apple-ios27.0 (-mkernel).
 *
 * VERIFIED WIRE PROTOCOL (cross-checked against yzddmr6/linux-sm8450-liuqin
 * commit ed0dad5d20d01abae222372e5c9981069311f22f):
 *   - drivers/rpmsg/qcom_glink_smem.c:
 *       * Descriptor item 478 (32 bytes):
 *           descs[0] = APPS tx_tail (ADSP rx_tail)
 *           descs[1] = APPS tx_head (ADSP rx_head)
 *           descs[2] = APPS rx_tail (ADSP tx_tail)
 *           descs[3] = APPS rx_head (ADSP tx_head)
 *       * FIFO_0 item 479 = APPS TX / ADSP RX circular ring (8-byte aligned)
 *       * FIFO_1 item 480 = ADSP TX / APPS RX circular ring (8-byte aligned)
 *       * FIFO_FULL_RESERVE = 8, FIFO_ALIGNMENT = 8, TX_BLOCKED_CMD_RESERVE = 8
 *   - drivers/rpmsg/qcom_glink_native.c & qcom_glink_native.h:
 *       * Base header: 8 bytes { le16 cmd, le16 param1, le32 param2 }
 *       * Data header: 16 bytes { glink_msg_hdr, le32 chunk_size, le32 left_size }
 *       * Intent cmd:  8 + count * 8 bytes { glink_msg_hdr, { le32 size, le32 iid }... }
 *       * Commands: VERSION(0), VERSION_ACK(1), OPEN(2), CLOSE(3), OPEN_ACK(4),
 *                   INTENT(5), RX_DONE(6), RX_INTENT_REQ(7), RX_INTENT_REQ_ACK(8),
 *                   TX_DATA(9), CLOSE_ACK(11), TX_DATA_CONT(12), READ_NOTIF(13),
 *                   RX_DONE_W_REUSE(14), SIGNALS(15).
 *   - Concurrent SM8475 ADSP channels:
 *       * "PMIC_RTR_ADSP_APPS" (BATTMGR / USB-C / AltMode)
 *       * "adsp_apps" / "apr_audio_svc" (AudioReach GPR v2 / Q6APM / PRM)
 */
#ifndef QCOM_GLINK_SMEM_H
#define QCOM_GLINK_SMEM_H

#include <stddef.h>
#include <stdint.h>
#ifndef __cplusplus
#include <stdbool.h>
#endif

#include "QcomIpcc.h"
#include "QcomSmem.h"

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * GLINK Native Wire Protocol Constants (qcom_glink_native.c / .h)
 * ========================================================================= */

#define QCOM_GLINK_VERSION_1                1u
#define QCOM_GLINK_FEATURE_INTENT_REUSE     (1u << 0)
#define QCOM_GLINK_FEATURE_MIGRATION        (1u << 1)
#define QCOM_GLINK_FEATURE_TRACER_PKT       (1u << 2)

#define QCOM_GLINK_FIFO_FULL_RESERVE        8u
#define QCOM_GLINK_FIFO_ALIGNMENT           8u
#define QCOM_GLINK_TX_BLOCKED_CMD_RESERVE   8u
#define QCOM_GLINK_MSG_HDR_BYTES            8u
#define QCOM_GLINK_TX_DATA_HDR_BYTES        16u
#define QCOM_GLINK_INTENT_SINGLE_BYTES      16u

/* Wire command IDs (exact values from drivers/rpmsg/qcom_glink_native.c) */
#define QCOM_GLINK_CMD_VERSION              0u
#define QCOM_GLINK_CMD_VERSION_ACK          1u
#define QCOM_GLINK_CMD_OPEN                 2u
#define QCOM_GLINK_CMD_CLOSE                3u
#define QCOM_GLINK_CMD_OPEN_ACK             4u
#define QCOM_GLINK_CMD_INTENT               5u
#define QCOM_GLINK_CMD_RX_DONE              6u
#define QCOM_GLINK_CMD_RX_INTENT_REQ        7u
#define QCOM_GLINK_CMD_RX_INTENT_REQ_ACK    8u
#define QCOM_GLINK_CMD_TX_DATA              9u
#define QCOM_GLINK_CMD_CLOSE_ACK            11u
#define QCOM_GLINK_CMD_TX_DATA_CONT         12u
#define QCOM_GLINK_CMD_READ_NOTIF           13u
#define QCOM_GLINK_CMD_RX_DONE_W_REUSE      14u
#define QCOM_GLINK_CMD_SIGNALS              15u

/* Well-known SM8475 ADSP GLINK channel names */
#define QCOM_GLINK_CHAN_PMIC_ADSP           "PMIC_RTR_ADSP_APPS"
#define QCOM_GLINK_CHAN_ADSP_AUDIO_GPR      "adsp_apps"
#define QCOM_GLINK_CHAN_ADSP_AUDIO_APR      "apr_audio_svc"

/* Static zero-allocation pool limits */
#define QCOM_GLINK_NAME_MAX                 32u
#define QCOM_GLINK_MAX_CHANNELS             8u
#define QCOM_GLINK_MAX_LOCAL_INTENTS        4u
#define QCOM_GLINK_MAX_REMOTE_INTENTS       16u
#define QCOM_GLINK_INTENT_BUF_SIZE          1024u

typedef enum {
    QCOM_GLINK_OK              =  0,
    QCOM_GLINK_ERR_NULL        = -1,
    QCOM_GLINK_ERR_BAD_ARG     = -2,
    QCOM_GLINK_ERR_UNINIT      = -3,
    QCOM_GLINK_ERR_NOT_UP      = -4,
    QCOM_GLINK_ERR_FULL        = -5,
    QCOM_GLINK_ERR_NOT_FOUND   = -6,
    QCOM_GLINK_ERR_NOT_OPEN    = -7,
    QCOM_GLINK_ERR_NO_INTENT   = -8,
    QCOM_GLINK_ERR_AGAIN       = -9,
    QCOM_GLINK_ERR_TOO_BIG     = -10,
    QCOM_GLINK_ERR_CORRUPT     = -11,
} QcomGlinkStatus;

typedef enum {
    QCOM_GLINK_ROLE_APPS   = 0u, /* TX on FIFO_0 (descs[0..1]), RX on FIFO_1 (descs[2..3]) */
    QCOM_GLINK_ROLE_REMOTE = 1u, /* TX on FIFO_1 (descs[2..3]), RX on FIFO_0 (descs[0..1]) */
} QcomGlinkRole;

typedef enum {
    QCOM_GLINK_EVT_LINK_UP       = 1u,
    QCOM_GLINK_EVT_REMOTE_OPEN   = 2u,
    QCOM_GLINK_EVT_CHANNEL_OPEN  = 3u,
    QCOM_GLINK_EVT_CHANNEL_CLOSE = 4u,
    QCOM_GLINK_EVT_INTENT_ACK    = 5u,
} QcomGlinkEventKind;

typedef void (*QcomGlinkKickFn)(void *ctx);

typedef void (*QcomGlinkRxCallback)(
    void *ctx,
    int channel_handle,
    const char *channel_name,
    const uint8_t *data,
    size_t len
);

typedef void (*QcomGlinkEventCallback)(
    void *ctx,
    QcomGlinkEventKind kind,
    int channel_handle,
    const char *channel_name,
    uint32_t param
);

/* Adapter binding QcomGlinkSmem TX kick directly to QcomIpcc doorbell. */
typedef struct {
    QcomIpcc *ipcc;
    uint16_t client_id;
    uint16_t signal_id;
} QcomGlinkIpccKick;

void qcom_glink_smem_ipcc_kick(void *ctx);

typedef struct {
    QcomGlinkRole role;
    uint32_t local_features;       /* 0 -> defaults to QCOM_GLINK_FEATURE_INTENT_REUSE */
    bool reset_local_ptrs;         /* true on cold bringup: zeroes own tx_head & rx_tail */
    QcomGlinkKickFn kick_fn;
    void *kick_ctx;
    QcomGlinkRxCallback default_rx_cb;
    void *default_rx_ctx;
    QcomGlinkEventCallback evt_cb;
    void *evt_ctx;
} QcomGlinkSmemConfig;

typedef struct {
    uint8_t *tail_ptr; /* 4-byte LE index in SMEM descriptor */
    uint8_t *head_ptr; /* 4-byte LE index in SMEM descriptor */
    uint8_t *fifo;
    size_t length;
} QcomGlinkSmemPipe;

typedef struct {
    bool active;
    bool reuse;
    uint32_t id;
    uint32_t size;
    uint32_t offset;
    uint8_t buf[QCOM_GLINK_INTENT_BUF_SIZE];
} QcomGlinkLocalIntent;

typedef struct {
    bool active;
    bool in_use;
    uint32_t id;
    uint32_t size;
} QcomGlinkRemoteIntent;

typedef struct {
    bool active;
    bool local_opened;
    bool local_open_acked;
    bool remote_opened;
    bool remote_open_acked;
    uint16_t lcid;
    uint16_t rcid;
    uint32_t remote_signals;
    char name[QCOM_GLINK_NAME_MAX];
    QcomGlinkRxCallback rx_cb;
    void *rx_ctx;
    uint32_t next_liid;
    QcomGlinkLocalIntent local_intents[QCOM_GLINK_MAX_LOCAL_INTENTS];
    QcomGlinkRemoteIntent remote_intents[QCOM_GLINK_MAX_REMOTE_INTENTS];
} QcomGlinkChannel;

typedef struct {
    bool initialized;
    QcomGlinkRole role;
    QcomGlinkSmemPipe tx;
    QcomGlinkSmemPipe rx;
    QcomGlinkKickFn kick_fn;
    void *kick_ctx;
    QcomGlinkRxCallback default_rx_cb;
    void *default_rx_ctx;
    QcomGlinkEventCallback evt_cb;
    void *evt_ctx;

    uint32_t local_features;
    uint32_t negotiated_features;
    bool version_sent;
    bool version_acked;
    bool remote_version_seen;
    bool sent_read_notif;

    uint16_t next_lcid;
    QcomGlinkChannel channels[QCOM_GLINK_MAX_CHANNELS];

    /* Transport counters */
    uint32_t tx_cmds;
    uint32_t rx_cmds;
    uint32_t tx_data_msgs;
    uint32_t rx_data_msgs;
    uint32_t kick_count;
    uint32_t wrap_tx_count;
    uint32_t wrap_rx_count;
} QcomGlinkSmem;

/* Initializes transport from resolved SMEM items 478/479/480. */
int qcom_glink_smem_init(
    QcomGlinkSmem *glink,
    const QcomSmemGlinkXprt *xprt,
    const QcomGlinkSmemConfig *cfg
);

/* Begins GLINK VERSION(1, features) negotiation and triggers IPCC doorbell. */
int qcom_glink_smem_start(QcomGlinkSmem *glink);

/* Returns true once VERSION handshake completed cleanly. */
bool qcom_glink_smem_is_up(const QcomGlinkSmem *glink);

/* FIFO availability inspection helpers (returns 0 on corrupt/uninit). */
size_t qcom_glink_smem_tx_avail(const QcomGlinkSmem *glink);
size_t qcom_glink_smem_rx_avail(const QcomGlinkSmem *glink);

/* Opens (or accepts a remote-initiated) channel by name. Returns handle in *out_handle. */
int qcom_glink_smem_open_channel(
    QcomGlinkSmem *glink,
    const char *name,
    QcomGlinkRxCallback rx_cb,
    void *rx_ctx,
    int *out_handle
);

/* Closes a channel (sends CMD_CLOSE). */
int qcom_glink_smem_close_channel(QcomGlinkSmem *glink, int handle);

/* Finds a channel handle by name, or returns QCOM_GLINK_ERR_NOT_FOUND. */
int qcom_glink_smem_find_channel(const QcomGlinkSmem *glink, const char *name);

/* Returns true when both OPEN and OPEN_ACK have completed in both directions. */
bool qcom_glink_smem_channel_is_open(const QcomGlinkSmem *glink, int handle);

/* Allocates and advertises a local RX intent (CMD_INTENT) for the channel. */
int qcom_glink_smem_queue_rx_intent(
    QcomGlinkSmem *glink,
    int handle,
    uint32_t size,
    bool reuse,
    uint32_t *out_liid
);

/* Requests a remote RX intent of `size` bytes (CMD_RX_INTENT_REQ). */
int qcom_glink_smem_request_intent(QcomGlinkSmem *glink, int handle, uint32_t size);

/* Sends a complete message on an open channel (single TX_DATA if it fits, or chunked
 * TX_DATA + TX_DATA_CONT when max_chunk_bytes > 0 and len > max_chunk_bytes). */
int qcom_glink_smem_send_chunked(
    QcomGlinkSmem *glink,
    int handle,
    const void *data,
    size_t len,
    size_t max_chunk_bytes
);

/* Convenience wrapper for qcom_glink_smem_send_chunked(..., 0). */
int qcom_glink_smem_send(QcomGlinkSmem *glink, int handle, const void *data, size_t len);

/* Polls and dispatches up to max_cmds commands from the RX FIFO.
 * Returns number of commands processed (>= 0), or negative QcomGlinkStatus on corruption. */
int qcom_glink_smem_poll_rx(QcomGlinkSmem *glink, uint32_t max_cmds);

#ifdef __cplusplus
}
#endif

#endif /* QCOM_GLINK_SMEM_H */
