/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "QcomGlinkSmem.h"

#include <string.h>

static uint16_t gl_rd16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t gl_rd32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void gl_wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void gl_wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint32_t pipe_rd_idx(const uint8_t *ptr)
{
    const volatile uint8_t *vp = (const volatile uint8_t *)ptr;
    const uint32_t v = (uint32_t)vp[0] |
                       ((uint32_t)vp[1] << 8) |
                       ((uint32_t)vp[2] << 16) |
                       ((uint32_t)vp[3] << 24);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return v;
}

static void pipe_wr_idx(uint8_t *ptr, uint32_t v)
{
    __atomic_thread_fence(__ATOMIC_RELEASE);
    volatile uint8_t *vp = (volatile uint8_t *)ptr;
    vp[0] = (uint8_t)(v & 0xFFu);
    vp[1] = (uint8_t)((v >> 8) & 0xFFu);
    vp[2] = (uint8_t)((v >> 16) & 0xFFu);
    vp[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static size_t align8(size_t n)
{
    return (n + 7u) & ~(size_t)7u;
}

static bool pipe_ptrs_valid(const QcomGlinkSmemPipe *p, uint32_t *out_head, uint32_t *out_tail)
{
    if (!p || !p->head_ptr || !p->tail_ptr || !p->fifo || p->length < QCOM_SMEM_GLINK_MIN_FIFO_BYTES) {
        return false;
    }
    const uint32_t head = pipe_rd_idx(p->head_ptr);
    const uint32_t tail = pipe_rd_idx(p->tail_ptr);
    if ((size_t)head >= p->length || (size_t)tail >= p->length) return false;
    if ((head & 7u) != 0u || (tail & 7u) != 0u) return false;
    if (out_head) *out_head = head;
    if (out_tail) *out_tail = tail;
    return true;
}

static void emit_event(
    QcomGlinkSmem *g,
    QcomGlinkEventKind kind,
    int handle,
    const char *name,
    uint32_t param
)
{
    if (g->evt_cb) {
        g->evt_cb(g->evt_ctx, kind, handle, name, param);
    }
}

void qcom_glink_smem_ipcc_kick(void *ctx)
{
    QcomGlinkIpccKick *k = (QcomGlinkIpccKick *)ctx;
    if (!k || !k->ipcc) return;
    (void)qcom_ipcc_send(k->ipcc, k->client_id, k->signal_id);
}

static void glink_kick(QcomGlinkSmem *g)
{
    g->kick_count++;
    if (g->kick_fn) {
        g->kick_fn(g->kick_ctx);
    }
}

size_t qcom_glink_smem_rx_avail(const QcomGlinkSmem *glink)
{
    if (!glink || !glink->initialized) return 0u;
    uint32_t head = 0u;
    uint32_t tail = 0u;
    if (!pipe_ptrs_valid(&glink->rx, &head, &tail)) return 0u;
    if (head < tail) {
        return glink->rx.length - (size_t)tail + (size_t)head;
    }
    return (size_t)(head - tail);
}

size_t qcom_glink_smem_tx_avail(const QcomGlinkSmem *glink)
{
    if (!glink || !glink->initialized) return 0u;
    uint32_t head = 0u;
    uint32_t tail = 0u;
    if (!pipe_ptrs_valid(&glink->tx, &head, &tail)) return 0u;

    size_t avail = 0u;
    if (tail <= head) {
        avail = glink->tx.length - (size_t)head + (size_t)tail;
    } else {
        avail = (size_t)(tail - head);
    }

    const size_t reserve = QCOM_GLINK_FIFO_FULL_RESERVE + QCOM_GLINK_TX_BLOCKED_CMD_RESERVE;
    if (avail <= reserve) return 0u;
    return avail - reserve;
}

/* Raw TX available including the TX_BLOCKED_CMD_RESERVE (for CMD_READ_NOTIF only). */
static size_t tx_avail_raw(const QcomGlinkSmem *glink)
{
    uint32_t head = 0u;
    uint32_t tail = 0u;
    if (!pipe_ptrs_valid(&glink->tx, &head, &tail)) return 0u;

    size_t avail = 0u;
    if (tail <= head) {
        avail = glink->tx.length - (size_t)head + (size_t)tail;
    } else {
        avail = (size_t)(tail - head);
    }
    if (avail <= QCOM_GLINK_FIFO_FULL_RESERVE) return 0u;
    return avail - QCOM_GLINK_FIFO_FULL_RESERVE;
}

static void rx_peek(QcomGlinkSmem *g, void *dst, size_t offset, size_t count)
{
    if (count == 0u) return;
    const size_t len = g->rx.length;
    size_t pos = ((size_t)pipe_rd_idx(g->rx.tail_ptr) + offset) % len;
    const size_t first = (count <= len - pos) ? count : (len - pos);
    memcpy(dst, g->rx.fifo + pos, first);
    if (first < count) {
        memcpy((uint8_t *)dst + first, g->rx.fifo, count - first);
        g->wrap_rx_count++;
    }
}

static void rx_advance(QcomGlinkSmem *g, size_t count)
{
    const size_t len = g->rx.length;
    const size_t aligned = align8(count);
    size_t tail = (size_t)pipe_rd_idx(g->rx.tail_ptr) + aligned;
    if (tail >= len) {
        tail %= len;
    }
    pipe_wr_idx(g->rx.tail_ptr, (uint32_t)tail);
}

static size_t tx_write_span(QcomGlinkSmem *g, size_t head, const uint8_t *src, size_t count)
{
    if (count == 0u) return head;
    const size_t len = g->tx.length;
    const size_t first = (count <= len - head) ? count : (len - head);
    memcpy(g->tx.fifo + head, src, first);
    if (first < count) {
        memcpy(g->tx.fifo, src + first, count - first);
        g->wrap_tx_count++;
    }
    head += count;
    if (head >= len) {
        head -= len;
    }
    return head;
}

static int tx_write_frame(
    QcomGlinkSmem *g,
    const uint8_t *hdr,
    size_t hlen,
    const uint8_t *data,
    size_t dlen,
    bool allow_blocked_reserve
)
{
    uint32_t head32 = 0u;
    uint32_t tail32 = 0u;
    if (!pipe_ptrs_valid(&g->tx, &head32, &tail32)) {
        return QCOM_GLINK_ERR_CORRUPT;
    }

    if (dlen > SIZE_MAX - hlen) return QCOM_GLINK_ERR_TOO_BIG;
    const size_t total = hlen + dlen;
    const size_t aligned_total = align8(total);
    if (aligned_total >= g->tx.length) return QCOM_GLINK_ERR_TOO_BIG;

    const size_t avail = allow_blocked_reserve ? tx_avail_raw(g) : qcom_glink_smem_tx_avail(g);
    if (avail < aligned_total) {
        if (!allow_blocked_reserve && !g->sent_read_notif &&
            tx_avail_raw(g) >= QCOM_GLINK_MSG_HDR_BYTES) {
            uint8_t notif[QCOM_GLINK_MSG_HDR_BYTES];
            gl_wr16(notif + 0u, QCOM_GLINK_CMD_READ_NOTIF);
            gl_wr16(notif + 2u, 0u);
            gl_wr32(notif + 4u, 0u);
            g->sent_read_notif = true;
            (void)tx_write_frame(g, notif, sizeof(notif), NULL, 0u, true);
        }
        return QCOM_GLINK_ERR_AGAIN;
    }

    size_t head = (size_t)head32;
    head = tx_write_span(g, head, hdr, hlen);
    if (data && dlen > 0u) {
        head = tx_write_span(g, head, data, dlen);
    }

    /* Zero-pad tail slack up to 8-byte boundary (clean, deterministic ring state). */
    const size_t pad = aligned_total - total;
    if (pad > 0u) {
        static const uint8_t kZero[8] = { 0u };
        head = tx_write_span(g, head, kZero, pad);
    }

    pipe_wr_idx(g->tx.head_ptr, (uint32_t)head);
    g->tx_cmds++;
    glink_kick(g);
    return QCOM_GLINK_OK;
}

static int tx_cmd_hdr(QcomGlinkSmem *g, uint16_t cmd, uint16_t p1, uint32_t p2)
{
    uint8_t msg[QCOM_GLINK_MSG_HDR_BYTES];
    gl_wr16(msg + 0u, cmd);
    gl_wr16(msg + 2u, p1);
    gl_wr32(msg + 4u, p2);
    return tx_write_frame(g, msg, sizeof(msg), NULL, 0u, false);
}

static int find_channel_by_name(const QcomGlinkSmem *g, const char *name)
{
    for (int i = 0; i < (int)QCOM_GLINK_MAX_CHANNELS; ++i) {
        if (g->channels[i].active && strcmp(g->channels[i].name, name) == 0) {
            return i;
        }
    }
    return QCOM_GLINK_ERR_NOT_FOUND;
}

static int find_channel_by_lcid(const QcomGlinkSmem *g, uint16_t lcid)
{
    if (lcid == 0u) return QCOM_GLINK_ERR_NOT_FOUND;
    for (int i = 0; i < (int)QCOM_GLINK_MAX_CHANNELS; ++i) {
        if (g->channels[i].active && g->channels[i].lcid == lcid) {
            return i;
        }
    }
    return QCOM_GLINK_ERR_NOT_FOUND;
}

static int find_channel_by_rcid(const QcomGlinkSmem *g, uint16_t rcid)
{
    if (rcid == 0u) return QCOM_GLINK_ERR_NOT_FOUND;
    for (int i = 0; i < (int)QCOM_GLINK_MAX_CHANNELS; ++i) {
        if (g->channels[i].active && g->channels[i].remote_opened && g->channels[i].rcid == rcid) {
            return i;
        }
    }
    return QCOM_GLINK_ERR_NOT_FOUND;
}

static int alloc_channel_slot(QcomGlinkSmem *g, const char *name)
{
    for (int i = 0; i < (int)QCOM_GLINK_MAX_CHANNELS; ++i) {
        if (!g->channels[i].active) {
            QcomGlinkChannel *ch = &g->channels[i];
            memset(ch, 0, sizeof(*ch));
            ch->active = true;
            ch->next_liid = 1u;
            const size_t nlen = strlen(name);
            memcpy(ch->name, name, nlen + 1u);
            return i;
        }
    }
    return QCOM_GLINK_ERR_FULL;
}

static uint16_t alloc_lcid(QcomGlinkSmem *g)
{
    for (uint32_t tries = 0u; tries < 65535u; ++tries) {
        uint16_t cand = g->next_lcid++;
        if (cand == 0u) {
            cand = 1u;
            g->next_lcid = 2u;
        }
        if (find_channel_by_lcid(g, cand) == QCOM_GLINK_ERR_NOT_FOUND) {
            return cand;
        }
    }
    return 0u;
}

static bool ch_is_fully_open(const QcomGlinkChannel *ch)
{
    return ch && ch->active &&
           ch->local_opened && ch->local_open_acked &&
           ch->remote_opened && ch->remote_open_acked;
}

static int send_open_cmd(QcomGlinkSmem *g, const QcomGlinkChannel *ch)
{
    const size_t name_len = strlen(ch->name) + 1u;
    uint8_t hdr[QCOM_GLINK_MSG_HDR_BYTES];
    gl_wr16(hdr + 0u, QCOM_GLINK_CMD_OPEN);
    gl_wr16(hdr + 2u, ch->lcid);
    gl_wr32(hdr + 4u, (uint32_t)name_len);
    return tx_write_frame(g, hdr, sizeof(hdr), (const uint8_t *)ch->name, name_len, false);
}

static int send_intent_cmd(QcomGlinkSmem *g, const QcomGlinkChannel *ch, const QcomGlinkLocalIntent *it)
{
    uint8_t cmd[QCOM_GLINK_INTENT_SINGLE_BYTES];
    gl_wr16(cmd + 0u, QCOM_GLINK_CMD_INTENT);
    gl_wr16(cmd + 2u, ch->lcid);
    gl_wr32(cmd + 4u, 1u);
    gl_wr32(cmd + 8u, it->size);
    gl_wr32(cmd + 12u, it->id);
    return tx_write_frame(g, cmd, sizeof(cmd), NULL, 0u, false);
}

int qcom_glink_smem_init(
    QcomGlinkSmem *glink,
    const QcomSmemGlinkXprt *xprt,
    const QcomGlinkSmemConfig *cfg
)
{
    if (!glink || !xprt || !cfg) return QCOM_GLINK_ERR_NULL;
    if (!xprt->desc_ptr || xprt->desc_size != QCOM_SMEM_GLINK_DESC_BYTES ||
        !xprt->fifo0_ptr || xprt->fifo0_size < QCOM_SMEM_GLINK_MIN_FIFO_BYTES ||
        (xprt->fifo0_size & 7u) != 0u ||
        !xprt->fifo1_ptr || xprt->fifo1_size < QCOM_SMEM_GLINK_MIN_FIFO_BYTES ||
        (xprt->fifo1_size & 7u) != 0u) {
        return QCOM_GLINK_ERR_BAD_ARG;
    }

    memset(glink, 0, sizeof(*glink));
    glink->role = cfg->role;
    glink->kick_fn = cfg->kick_fn;
    glink->kick_ctx = cfg->kick_ctx;
    glink->default_rx_cb = cfg->default_rx_cb;
    glink->default_rx_ctx = cfg->default_rx_ctx;
    glink->evt_cb = cfg->evt_cb;
    glink->evt_ctx = cfg->evt_ctx;
    glink->local_features = cfg->local_features ? cfg->local_features : QCOM_GLINK_FEATURE_INTENT_REUSE;
    glink->negotiated_features = glink->local_features;
    glink->next_lcid = 1u;

    /* SMEM descriptor item 478 layout (drivers/rpmsg/qcom_glink_smem.c:287-290):
     *   descs[0] = APPS tx_tail, descs[1] = APPS tx_head,
     *   descs[2] = APPS rx_tail, descs[3] = APPS rx_head. */
    if (cfg->role == QCOM_GLINK_ROLE_APPS) {
        glink->tx.tail_ptr = xprt->desc_ptr + 0u;
        glink->tx.head_ptr = xprt->desc_ptr + 4u;
        glink->tx.fifo = xprt->fifo0_ptr;
        glink->tx.length = xprt->fifo0_size;

        glink->rx.tail_ptr = xprt->desc_ptr + 8u;
        glink->rx.head_ptr = xprt->desc_ptr + 12u;
        glink->rx.fifo = xprt->fifo1_ptr;
        glink->rx.length = xprt->fifo1_size;
    } else {
        glink->tx.tail_ptr = xprt->desc_ptr + 8u;
        glink->tx.head_ptr = xprt->desc_ptr + 12u;
        glink->tx.fifo = xprt->fifo1_ptr;
        glink->tx.length = xprt->fifo1_size;

        glink->rx.tail_ptr = xprt->desc_ptr + 0u;
        glink->rx.head_ptr = xprt->desc_ptr + 4u;
        glink->rx.fifo = xprt->fifo0_ptr;
        glink->rx.length = xprt->fifo0_size;
    }

    if (cfg->reset_local_ptrs) {
        pipe_wr_idx(glink->tx.head_ptr, 0u);
        pipe_wr_idx(glink->rx.tail_ptr, 0u);
    }

    glink->initialized = true;
    return QCOM_GLINK_OK;
}

int qcom_glink_smem_start(QcomGlinkSmem *glink)
{
    if (!glink) return QCOM_GLINK_ERR_NULL;
    if (!glink->initialized) return QCOM_GLINK_ERR_UNINIT;

    const int rc = tx_cmd_hdr(glink, QCOM_GLINK_CMD_VERSION,
                              QCOM_GLINK_VERSION_1, glink->local_features);
    if (rc == QCOM_GLINK_OK) {
        glink->version_sent = true;
    }
    return rc;
}

bool qcom_glink_smem_is_up(const QcomGlinkSmem *glink)
{
    return glink && glink->initialized && glink->version_acked;
}

int qcom_glink_smem_find_channel(const QcomGlinkSmem *glink, const char *name)
{
    if (!glink || !name) return QCOM_GLINK_ERR_NULL;
    if (!glink->initialized) return QCOM_GLINK_ERR_UNINIT;
    return find_channel_by_name(glink, name);
}

bool qcom_glink_smem_channel_is_open(const QcomGlinkSmem *glink, int handle)
{
    if (!glink || !glink->initialized || handle < 0 || handle >= (int)QCOM_GLINK_MAX_CHANNELS) {
        return false;
    }
    return ch_is_fully_open(&glink->channels[handle]);
}

int qcom_glink_smem_open_channel(
    QcomGlinkSmem *glink,
    const char *name,
    QcomGlinkRxCallback rx_cb,
    void *rx_ctx,
    int *out_handle
)
{
    if (!glink || !name) return QCOM_GLINK_ERR_NULL;
    if (!glink->initialized) return QCOM_GLINK_ERR_UNINIT;
    if (!glink->version_acked) return QCOM_GLINK_ERR_NOT_UP;

    const size_t nlen = strlen(name);
    if (nlen == 0u || nlen >= QCOM_GLINK_NAME_MAX) {
        return QCOM_GLINK_ERR_BAD_ARG;
    }

    int idx = find_channel_by_name(glink, name);
    bool newly_allocated = false;
    if (idx < 0) {
        idx = alloc_channel_slot(glink, name);
        if (idx < 0) return idx;
        newly_allocated = true;
    }

    QcomGlinkChannel *ch = &glink->channels[idx];
    ch->rx_cb = rx_cb;
    ch->rx_ctx = rx_ctx;

    if (!ch->local_opened) {
        const uint16_t lcid = alloc_lcid(glink);
        if (lcid == 0u) {
            if (newly_allocated) ch->active = false;
            return QCOM_GLINK_ERR_FULL;
        }
        ch->lcid = lcid;

        /* If remote already opened this channel, send OPEN_ACK(rcid) before OPEN(lcid, name),
         * matching qcom_glink_create_remote() in drivers/rpmsg/qcom_glink_native.c:1329-1331. */
        if (ch->remote_opened && !ch->remote_open_acked) {
            const int ack_rc = tx_cmd_hdr(glink, QCOM_GLINK_CMD_OPEN_ACK, ch->rcid, 0u);
            if (ack_rc != QCOM_GLINK_OK) {
                ch->lcid = 0u;
                return ack_rc;
            }
            ch->remote_open_acked = true;
        }

        const int open_rc = send_open_cmd(glink, ch);
        if (open_rc != QCOM_GLINK_OK) {
            ch->lcid = 0u;
            if (newly_allocated) ch->active = false;
            return open_rc;
        }
        ch->local_opened = true;
    }

    if (out_handle) *out_handle = idx;
    return QCOM_GLINK_OK;
}

int qcom_glink_smem_close_channel(QcomGlinkSmem *glink, int handle)
{
    if (!glink) return QCOM_GLINK_ERR_NULL;
    if (!glink->initialized) return QCOM_GLINK_ERR_UNINIT;
    if (handle < 0 || handle >= (int)QCOM_GLINK_MAX_CHANNELS) return QCOM_GLINK_ERR_BAD_ARG;

    QcomGlinkChannel *ch = &glink->channels[handle];
    if (!ch->active || !ch->local_opened) return QCOM_GLINK_ERR_NOT_OPEN;

    return tx_cmd_hdr(glink, QCOM_GLINK_CMD_CLOSE, ch->lcid, 0u);
}

int qcom_glink_smem_queue_rx_intent(
    QcomGlinkSmem *glink,
    int handle,
    uint32_t size,
    bool reuse,
    uint32_t *out_liid
)
{
    if (!glink) return QCOM_GLINK_ERR_NULL;
    if (!glink->initialized) return QCOM_GLINK_ERR_UNINIT;
    if (handle < 0 || handle >= (int)QCOM_GLINK_MAX_CHANNELS) return QCOM_GLINK_ERR_BAD_ARG;
    if (size == 0u || size > QCOM_GLINK_INTENT_BUF_SIZE) return QCOM_GLINK_ERR_TOO_BIG;

    QcomGlinkChannel *ch = &glink->channels[handle];
    if (!ch_is_fully_open(ch)) return QCOM_GLINK_ERR_NOT_OPEN;

    for (unsigned i = 0u; i < QCOM_GLINK_MAX_LOCAL_INTENTS; ++i) {
        if (!ch->local_intents[i].active) {
            QcomGlinkLocalIntent *it = &ch->local_intents[i];
            it->id = ch->next_liid++;
            if (it->id == 0u) it->id = ch->next_liid++;
            it->size = size;
            it->offset = 0u;
            it->reuse = reuse && ((glink->negotiated_features & QCOM_GLINK_FEATURE_INTENT_REUSE) != 0u);
            it->active = true;

            const int rc = send_intent_cmd(glink, ch, it);
            if (rc != QCOM_GLINK_OK) {
                it->active = false;
                return rc;
            }
            if (out_liid) *out_liid = it->id;
            return QCOM_GLINK_OK;
        }
    }
    return QCOM_GLINK_ERR_FULL;
}

int qcom_glink_smem_request_intent(QcomGlinkSmem *glink, int handle, uint32_t size)
{
    if (!glink) return QCOM_GLINK_ERR_NULL;
    if (!glink->initialized) return QCOM_GLINK_ERR_UNINIT;
    if (handle < 0 || handle >= (int)QCOM_GLINK_MAX_CHANNELS) return QCOM_GLINK_ERR_BAD_ARG;
    if (size == 0u) return QCOM_GLINK_ERR_BAD_ARG;

    QcomGlinkChannel *ch = &glink->channels[handle];
    if (!ch_is_fully_open(ch)) return QCOM_GLINK_ERR_NOT_OPEN;

    return tx_cmd_hdr(glink, QCOM_GLINK_CMD_RX_INTENT_REQ, ch->lcid, size);
}

int qcom_glink_smem_send_chunked(
    QcomGlinkSmem *glink,
    int handle,
    const void *data,
    size_t len,
    size_t max_chunk_bytes
)
{
    if (!glink || !data) return QCOM_GLINK_ERR_NULL;
    if (!glink->initialized) return QCOM_GLINK_ERR_UNINIT;
    if (handle < 0 || handle >= (int)QCOM_GLINK_MAX_CHANNELS) return QCOM_GLINK_ERR_BAD_ARG;
    if (len == 0u || len > UINT32_MAX) return QCOM_GLINK_ERR_BAD_ARG;

    QcomGlinkChannel *ch = &glink->channels[handle];
    if (!ch_is_fully_open(ch)) return QCOM_GLINK_ERR_NOT_OPEN;

    /* Best-fit remote intent selection (matches __qcom_glink_send lines 1535-1546). */
    QcomGlinkRemoteIntent *chosen = NULL;
    for (unsigned i = 0u; i < QCOM_GLINK_MAX_REMOTE_INTENTS; ++i) {
        QcomGlinkRemoteIntent *ri = &ch->remote_intents[i];
        if (!ri->active || ri->in_use || ri->size < len) continue;
        if (!chosen || ri->size < chosen->size) {
            chosen = ri;
            if (chosen->size == len) break;
        }
    }
    if (!chosen) return QCOM_GLINK_ERR_NO_INTENT;

    const size_t chunk_cap = (max_chunk_bytes > 0u) ? max_chunk_bytes : len;
    /* Pre-check total wire footprint across all chunks so send is atomic against FIFO fullness. */
    size_t wire_needed = 0u;
    size_t off_check = 0u;
    while (off_check < len) {
        const size_t rem = len - off_check;
        const size_t c = rem > chunk_cap ? chunk_cap : rem;
        const size_t step = align8(QCOM_GLINK_TX_DATA_HDR_BYTES + c);
        if (step > SIZE_MAX - wire_needed) return QCOM_GLINK_ERR_TOO_BIG;
        wire_needed += step;
        off_check += c;
    }

    const size_t max_usable = glink->tx.length -
                              (QCOM_GLINK_FIFO_FULL_RESERVE + QCOM_GLINK_TX_BLOCKED_CMD_RESERVE);
    if (wire_needed > max_usable) return QCOM_GLINK_ERR_TOO_BIG;

    if (qcom_glink_smem_tx_avail(glink) < wire_needed) {
        if (!glink->sent_read_notif && tx_avail_raw(glink) >= QCOM_GLINK_MSG_HDR_BYTES) {
            uint8_t notif[QCOM_GLINK_MSG_HDR_BYTES];
            gl_wr16(notif + 0u, QCOM_GLINK_CMD_READ_NOTIF);
            gl_wr16(notif + 2u, 0u);
            gl_wr32(notif + 4u, 0u);
            glink->sent_read_notif = true;
            (void)tx_write_frame(glink, notif, sizeof(notif), NULL, 0u, true);
        }
        return QCOM_GLINK_ERR_AGAIN;
    }

    chosen->in_use = true;
    const uint8_t *src = (const uint8_t *)data;
    size_t offset = 0u;
    while (offset < len) {
        const size_t rem = len - offset;
        const size_t c = rem > chunk_cap ? chunk_cap : rem;
        const size_t left = rem - c;

        uint8_t hdr[QCOM_GLINK_TX_DATA_HDR_BYTES];
        gl_wr16(hdr + 0u, (offset == 0u) ? QCOM_GLINK_CMD_TX_DATA : QCOM_GLINK_CMD_TX_DATA_CONT);
        gl_wr16(hdr + 2u, ch->lcid);
        gl_wr32(hdr + 4u, chosen->id);
        gl_wr32(hdr + 8u, (uint32_t)c);
        gl_wr32(hdr + 12u, (uint32_t)left);

        const int rc = tx_write_frame(glink, hdr, sizeof(hdr), src + offset, c, false);
        if (rc != QCOM_GLINK_OK) {
            if (offset == 0u) chosen->in_use = false;
            return rc;
        }
        offset += c;
    }

    glink->tx_data_msgs++;
    return QCOM_GLINK_OK;
}

int qcom_glink_smem_send(QcomGlinkSmem *glink, int handle, const void *data, size_t len)
{
    return qcom_glink_smem_send_chunked(glink, handle, data, len, 0u);
}

static void handle_rx_version(QcomGlinkSmem *g, uint16_t ver, uint32_t feat)
{
    rx_advance(g, QCOM_GLINK_MSG_HDR_BYTES);
    if (ver == 0u) return;

    if (ver == QCOM_GLINK_VERSION_1) {
        g->negotiated_features = g->local_features & feat;
        g->remote_version_seen = true;
    }
    (void)tx_cmd_hdr(g, QCOM_GLINK_CMD_VERSION_ACK, QCOM_GLINK_VERSION_1, g->negotiated_features);
}

static void handle_rx_version_ack(QcomGlinkSmem *g, uint16_t ver, uint32_t feat)
{
    rx_advance(g, QCOM_GLINK_MSG_HDR_BYTES);
    if (ver == 0u) return;

    if (ver == QCOM_GLINK_VERSION_1) {
        if (feat == g->local_features) {
            const bool was_up = g->version_acked;
            g->negotiated_features = feat;
            g->version_acked = true;
            if (!was_up) {
                emit_event(g, QCOM_GLINK_EVT_LINK_UP, -1, NULL, g->negotiated_features);
            }
            return;
        }
        /* Narrow features and re-negotiate (qcom_glink_native.c:687-690). */
        g->local_features &= feat;
        g->negotiated_features = g->local_features;
    }
    (void)tx_cmd_hdr(g, QCOM_GLINK_CMD_VERSION, QCOM_GLINK_VERSION_1, g->local_features);
}

static int handle_rx_open(QcomGlinkSmem *g, uint16_t rcid, uint32_t param2, size_t avail)
{
    const size_t name_len = (size_t)(param2 & 0xFFFFu);
    const size_t total = align8(QCOM_GLINK_MSG_HDR_BYTES + name_len);
    if (name_len == 0u || name_len > QCOM_GLINK_NAME_MAX || total > g->rx.length) {
        return QCOM_GLINK_ERR_CORRUPT;
    }
    if (avail < total) return QCOM_GLINK_ERR_AGAIN;

    char name_buf[QCOM_GLINK_NAME_MAX + 1u];
    memset(name_buf, 0, sizeof(name_buf));
    rx_peek(g, name_buf, QCOM_GLINK_MSG_HDR_BYTES, name_len);
    name_buf[QCOM_GLINK_NAME_MAX] = '\0';
    rx_advance(g, total);

    if (name_buf[0] == '\0') return QCOM_GLINK_ERR_CORRUPT;

    int idx = find_channel_by_name(g, name_buf);
    bool remote_initiated = false;
    if (idx < 0) {
        idx = alloc_channel_slot(g, name_buf);
        if (idx < 0) return QCOM_GLINK_OK; /* drop if channel table full */
        remote_initiated = true;
    }

    QcomGlinkChannel *ch = &g->channels[idx];
    ch->rcid = rcid;
    ch->remote_opened = true;

    if (remote_initiated) {
        emit_event(g, QCOM_GLINK_EVT_REMOTE_OPEN, idx, ch->name, rcid);
    } else if (ch->local_opened && !ch->remote_open_acked) {
        if (tx_cmd_hdr(g, QCOM_GLINK_CMD_OPEN_ACK, ch->rcid, 0u) == QCOM_GLINK_OK) {
            ch->remote_open_acked = true;
        }
        if (ch_is_fully_open(ch)) {
            emit_event(g, QCOM_GLINK_EVT_CHANNEL_OPEN, idx, ch->name, ch->lcid);
        }
    }
    return QCOM_GLINK_OK;
}

static void handle_rx_open_ack(QcomGlinkSmem *g, uint16_t lcid)
{
    rx_advance(g, QCOM_GLINK_MSG_HDR_BYTES);
    const int idx = find_channel_by_lcid(g, lcid);
    if (idx < 0) return;

    QcomGlinkChannel *ch = &g->channels[idx];
    const bool was_open = ch_is_fully_open(ch);
    ch->local_open_acked = true;
    if (!was_open && ch_is_fully_open(ch)) {
        emit_event(g, QCOM_GLINK_EVT_CHANNEL_OPEN, idx, ch->name, ch->lcid);
    }
}

static void handle_rx_close(QcomGlinkSmem *g, uint16_t rcid)
{
    rx_advance(g, QCOM_GLINK_MSG_HDR_BYTES);
    const int idx = find_channel_by_rcid(g, rcid);
    if (idx < 0) return;

    QcomGlinkChannel *ch = &g->channels[idx];
    (void)tx_cmd_hdr(g, QCOM_GLINK_CMD_CLOSE_ACK, rcid, 0u);
    ch->remote_opened = false;
    ch->remote_open_acked = false;
    ch->rcid = 0u;
    emit_event(g, QCOM_GLINK_EVT_CHANNEL_CLOSE, idx, ch->name, rcid);
    if (!ch->local_opened) {
        ch->active = false;
    }
}

static void handle_rx_close_ack(QcomGlinkSmem *g, uint16_t lcid)
{
    rx_advance(g, QCOM_GLINK_MSG_HDR_BYTES);
    const int idx = find_channel_by_lcid(g, lcid);
    if (idx < 0) return;

    QcomGlinkChannel *ch = &g->channels[idx];
    ch->local_opened = false;
    ch->local_open_acked = false;
    ch->lcid = 0u;
    if (!ch->remote_opened) {
        ch->active = false;
    }
}

static int handle_rx_intent(QcomGlinkSmem *g, uint16_t rcid, uint32_t count, size_t avail)
{
    if (count > 256u) return QCOM_GLINK_ERR_CORRUPT;
    const size_t total = QCOM_GLINK_MSG_HDR_BYTES + (size_t)count * 8u;
    if (total > g->rx.length) return QCOM_GLINK_ERR_CORRUPT;
    if (avail < total) return QCOM_GLINK_ERR_AGAIN;

    const int idx = find_channel_by_rcid(g, rcid);
    if (idx >= 0) {
        QcomGlinkChannel *ch = &g->channels[idx];
        for (uint32_t i = 0u; i < count; ++i) {
            uint8_t pair[8];
            rx_peek(g, pair, QCOM_GLINK_MSG_HDR_BYTES + (size_t)i * 8u, sizeof(pair));
            const uint32_t sz = gl_rd32(pair + 0u);
            const uint32_t iid = gl_rd32(pair + 4u);

            bool stored = false;
            for (unsigned j = 0u; j < QCOM_GLINK_MAX_REMOTE_INTENTS; ++j) {
                if (ch->remote_intents[j].active && ch->remote_intents[j].id == iid) {
                    ch->remote_intents[j].size = sz;
                    ch->remote_intents[j].in_use = false;
                    stored = true;
                    break;
                }
            }
            if (!stored) {
                for (unsigned j = 0u; j < QCOM_GLINK_MAX_REMOTE_INTENTS; ++j) {
                    if (!ch->remote_intents[j].active) {
                        ch->remote_intents[j].active = true;
                        ch->remote_intents[j].in_use = false;
                        ch->remote_intents[j].id = iid;
                        ch->remote_intents[j].size = sz;
                        break;
                    }
                }
            }
        }
    }

    rx_advance(g, total);
    return QCOM_GLINK_OK;
}

static void handle_rx_done(QcomGlinkSmem *g, uint16_t rcid, uint32_t riid, bool reuse)
{
    rx_advance(g, QCOM_GLINK_MSG_HDR_BYTES);
    const int idx = find_channel_by_rcid(g, rcid);
    if (idx < 0) return;

    QcomGlinkChannel *ch = &g->channels[idx];
    for (unsigned i = 0u; i < QCOM_GLINK_MAX_REMOTE_INTENTS; ++i) {
        QcomGlinkRemoteIntent *ri = &ch->remote_intents[i];
        if (ri->active && ri->id == riid) {
            ri->in_use = false;
            if (!reuse) {
                ri->active = false;
            }
            break;
        }
    }
}

static void handle_rx_intent_req(QcomGlinkSmem *g, uint16_t rcid, uint32_t req_size)
{
    rx_advance(g, QCOM_GLINK_MSG_HDR_BYTES);
    const int idx = find_channel_by_rcid(g, rcid);
    if (idx < 0) return;

    QcomGlinkChannel *ch = &g->channels[idx];
    bool granted = false;
    if (req_size > 0u && req_size <= QCOM_GLINK_INTENT_BUF_SIZE) {
        if (qcom_glink_smem_queue_rx_intent(g, idx, req_size, false, NULL) == QCOM_GLINK_OK) {
            granted = true;
        }
    }
    (void)tx_cmd_hdr(g, QCOM_GLINK_CMD_RX_INTENT_REQ_ACK, ch->lcid, granted ? 1u : 0u);
}

static void handle_rx_intent_req_ack(QcomGlinkSmem *g, uint16_t rcid, uint32_t granted)
{
    rx_advance(g, QCOM_GLINK_MSG_HDR_BYTES);
    const int idx = find_channel_by_rcid(g, rcid);
    if (idx < 0) return;
    emit_event(g, QCOM_GLINK_EVT_INTENT_ACK, idx, g->channels[idx].name, granted);
}

static int handle_rx_data(QcomGlinkSmem *g, bool is_cont, size_t avail)
{
    if (avail < QCOM_GLINK_TX_DATA_HDR_BYTES) return QCOM_GLINK_ERR_AGAIN;

    uint8_t hdr[QCOM_GLINK_TX_DATA_HDR_BYTES];
    rx_peek(g, hdr, 0u, sizeof(hdr));
    const uint16_t rcid = gl_rd16(hdr + 2u);
    const uint32_t liid = gl_rd32(hdr + 4u);
    const uint32_t chunk_size = gl_rd32(hdr + 8u);
    const uint32_t left_size = gl_rd32(hdr + 12u);

    if (chunk_size > g->rx.length) return QCOM_GLINK_ERR_CORRUPT;
    const size_t total = align8(QCOM_GLINK_TX_DATA_HDR_BYTES + (size_t)chunk_size);
    if (total > g->rx.length) return QCOM_GLINK_ERR_CORRUPT;
    if (avail < total) return QCOM_GLINK_ERR_AGAIN;

    const int idx = find_channel_by_rcid(g, rcid);
    if (idx < 0) {
        rx_advance(g, total);
        return QCOM_GLINK_OK;
    }

    QcomGlinkChannel *ch = &g->channels[idx];
    QcomGlinkLocalIntent *intent = NULL;
    for (unsigned i = 0u; i < QCOM_GLINK_MAX_LOCAL_INTENTS; ++i) {
        if (ch->local_intents[i].active && ch->local_intents[i].id == liid) {
            intent = &ch->local_intents[i];
            break;
        }
    }

    if (!intent) {
        rx_advance(g, total);
        return QCOM_GLINK_OK;
    }

    if (!is_cont) {
        intent->offset = 0u;
    }

    if (chunk_size > intent->size - intent->offset ||
        chunk_size > QCOM_GLINK_INTENT_BUF_SIZE - intent->offset) {
        intent->offset = 0u;
        rx_advance(g, total);
        return QCOM_GLINK_ERR_CORRUPT;
    }

    if (chunk_size > 0u) {
        rx_peek(g, intent->buf + intent->offset, QCOM_GLINK_TX_DATA_HDR_BYTES, chunk_size);
        intent->offset += chunk_size;
    }

    rx_advance(g, total);

    if (left_size == 0u) {
        const size_t msg_len = intent->offset;
        g->rx_data_msgs++;

        if (ch->rx_cb) {
            ch->rx_cb(ch->rx_ctx, idx, ch->name, intent->buf, msg_len);
        } else if (g->default_rx_cb) {
            g->default_rx_cb(g->default_rx_ctx, idx, ch->name, intent->buf, msg_len);
        }

        const bool reuse = intent->reuse;
        const uint32_t done_id = intent->id;
        intent->offset = 0u;
        if (!reuse) {
            intent->active = false;
        }
        (void)tx_cmd_hdr(g,
                         reuse ? QCOM_GLINK_CMD_RX_DONE_W_REUSE : QCOM_GLINK_CMD_RX_DONE,
                         ch->lcid,
                         done_id);
    }

    return QCOM_GLINK_OK;
}

int qcom_glink_smem_poll_rx(QcomGlinkSmem *glink, uint32_t max_cmds)
{
    if (!glink) return QCOM_GLINK_ERR_NULL;
    if (!glink->initialized) return QCOM_GLINK_ERR_UNINIT;
    if (max_cmds == 0u) return QCOM_GLINK_ERR_BAD_ARG;

    uint32_t h = 0u;
    uint32_t t = 0u;
    if (!pipe_ptrs_valid(&glink->rx, &h, &t)) {
        return QCOM_GLINK_ERR_CORRUPT;
    }

    /* Any RX progress implies remote may have freed TX space too; clear read_notif latch. */
    glink->sent_read_notif = false;

    uint32_t processed = 0u;
    while (processed < max_cmds) {
        const size_t avail = qcom_glink_smem_rx_avail(glink);
        if (avail < QCOM_GLINK_MSG_HDR_BYTES) break;

        uint8_t msg[QCOM_GLINK_MSG_HDR_BYTES];
        rx_peek(glink, msg, 0u, sizeof(msg));
        const uint16_t cmd = gl_rd16(msg + 0u);
        const uint16_t p1 = gl_rd16(msg + 2u);
        const uint32_t p2 = gl_rd32(msg + 4u);

        int rc = QCOM_GLINK_OK;
        switch (cmd) {
        case QCOM_GLINK_CMD_VERSION:
            handle_rx_version(glink, p1, p2);
            break;
        case QCOM_GLINK_CMD_VERSION_ACK:
            handle_rx_version_ack(glink, p1, p2);
            break;
        case QCOM_GLINK_CMD_OPEN:
            rc = handle_rx_open(glink, p1, p2, avail);
            break;
        case QCOM_GLINK_CMD_OPEN_ACK:
            handle_rx_open_ack(glink, p1);
            break;
        case QCOM_GLINK_CMD_CLOSE:
            handle_rx_close(glink, p1);
            break;
        case QCOM_GLINK_CMD_CLOSE_ACK:
            handle_rx_close_ack(glink, p1);
            break;
        case QCOM_GLINK_CMD_INTENT:
            rc = handle_rx_intent(glink, p1, p2, avail);
            break;
        case QCOM_GLINK_CMD_RX_DONE:
            handle_rx_done(glink, p1, p2, false);
            break;
        case QCOM_GLINK_CMD_RX_DONE_W_REUSE:
            handle_rx_done(glink, p1, p2, true);
            break;
        case QCOM_GLINK_CMD_RX_INTENT_REQ:
            handle_rx_intent_req(glink, p1, p2);
            break;
        case QCOM_GLINK_CMD_RX_INTENT_REQ_ACK:
            handle_rx_intent_req_ack(glink, p1, p2);
            break;
        case QCOM_GLINK_CMD_TX_DATA:
            rc = handle_rx_data(glink, false, avail);
            break;
        case QCOM_GLINK_CMD_TX_DATA_CONT:
            rc = handle_rx_data(glink, true, avail);
            break;
        case QCOM_GLINK_CMD_READ_NOTIF:
            rx_advance(glink, QCOM_GLINK_MSG_HDR_BYTES);
            glink_kick(glink);
            break;
        case QCOM_GLINK_CMD_SIGNALS: {
            rx_advance(glink, QCOM_GLINK_MSG_HDR_BYTES);
            const int idx = find_channel_by_rcid(glink, p1);
            if (idx >= 0) {
                glink->channels[idx].remote_signals = p2;
            }
            break;
        }
        default:
            return QCOM_GLINK_ERR_CORRUPT;
        }

        if (rc == QCOM_GLINK_ERR_AGAIN) break;
        if (rc < 0) return rc;

        glink->rx_cmds++;
        processed++;
    }

    return (int)processed;
}
