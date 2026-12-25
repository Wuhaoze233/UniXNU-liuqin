/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Qualcomm SM8475 (Xiaomi Pad 6 Pro / liuqin) ADSP AudioReach GPR v2 Codec,
 * SPF Playback & WCD9380 Capture Graph Sequencer, and 19.2 MHz QTimer
 * Real-Time Ring-Buffer Pacer.
 *
 * Pure C11 implementation: zero dynamic allocation, zero floating point,
 * compatible with Linux host clang/gcc and arm64e-apple-ios27.0 -mkernel.
 */
#include "LiuqinAudioReach.h"

#include <string.h>

/* =========================================================================
 * Internal Little-Endian Wire Helpers & Bounded Packet Writer
 * ========================================================================= */

#define APM_CMD_HDR_BYTES           16u
#define APM_PARAM_HDR_BYTES         16u
#define PRM_CLK_CFG_PARAM_ID        0x080010E2u
#define PRM_HW_CORE_VOTE_PARAM_ID   0x080010E7u
#define AR_PORT_OUT_DEFAULT         0x00000001u
#define AR_PORT_IN_DEFAULT          0x00000002u

static inline void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline bool valid_gpr_domain(uint32_t domain)
{
    return domain >= LIUQIN_GPR_DOMAIN_MODEM && domain <= LIUQIN_GPR_DOMAIN_SDSP;
}

typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t len;
    bool overflow;
} ArWriter;

static void w_init(ArWriter *w, uint8_t *buf, size_t cap)
{
    w->buf = buf;
    w->cap = cap > LIUQIN_GPR_MAX_PACKET ? LIUQIN_GPR_MAX_PACKET : cap;
    w->len = 0u;
    w->overflow = (buf == NULL);
}

static void w_u16(ArWriter *w, uint16_t v)
{
    if (w->overflow || w->len + 2u > w->cap) {
        w->overflow = true;
        return;
    }
    put_le16(w->buf + w->len, v);
    w->len += 2u;
}

static void w_u32(ArWriter *w, uint32_t v)
{
    if (w->overflow || w->len + 4u > w->cap) {
        w->overflow = true;
        return;
    }
    put_le32(w->buf + w->len, v);
    w->len += 4u;
}

static void w_pad8(ArWriter *w)
{
    while (!w->overflow && (w->len & 7u) != 0u) {
        if (w->len + 1u > w->cap) {
            w->overflow = true;
            return;
        }
        w->buf[w->len++] = 0u;
    }
}

static size_t w_apm_cmd_begin(ArWriter *w)
{
    const size_t at = w->len;
    w_u32(w, 0u); /* mem_map_handle = 0 (in-band) */
    w_u32(w, 0u); /* payload_address_lsw */
    w_u32(w, 0u); /* payload_address_msw */
    w_u32(w, 0u); /* payload_size (patched at w_apm_cmd_end) */
    return at;
}

static void w_apm_cmd_end(ArWriter *w, size_t cmd_start)
{
    if (w->overflow || cmd_start + APM_CMD_HDR_BYTES > w->len) {
        w->overflow = true;
        return;
    }
    const uint32_t body = (uint32_t)(w->len - (cmd_start + APM_CMD_HDR_BYTES));
    put_le32(w->buf + cmd_start + 12u, body);
}

static size_t w_param_begin(ArWriter *w, uint32_t iid, uint32_t pid)
{
    const size_t at = w->len;
    w_u32(w, iid);
    w_u32(w, pid);
    w_u32(w, 0u); /* param_size (patched at w_param_end) */
    w_u32(w, 0u); /* error_code / reserved */
    return at;
}

static void w_param_end(ArWriter *w, size_t param_start)
{
    if (w->overflow || param_start + APM_PARAM_HDR_BYTES > w->len) {
        w->overflow = true;
        return;
    }
    const uint32_t size = (uint32_t)(w->len - (param_start + APM_PARAM_HDR_BYTES));
    put_le32(w->buf + param_start + 8u, size);
    w_pad8(w);
}

static int32_t finish_gpr(
    uint8_t *out,
    size_t cap,
    uint32_t src_port,
    uint32_t dst_port,
    uint32_t token,
    uint32_t opcode,
    const ArWriter *payload_w
)
{
    if (!payload_w || payload_w->overflow) return (int32_t)LIUQIN_GPR_ERR_CAPACITY;
    LiuqinGprPacket hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.version = LIUQIN_GPR_WIRE_VERSION;
    hdr.dst_domain = LIUQIN_GPR_DOMAIN_ADSP;
    hdr.src_domain = LIUQIN_GPR_DOMAIN_APPS;
    hdr.src_port = src_port;
    hdr.dst_port = dst_port;
    hdr.token = token;
    hdr.opcode = opcode;
    return liuqin_gpr_encode(out, cap, &hdr, payload_w->buf, (uint32_t)payload_w->len);
}

/* =========================================================================
 * 1. GPR v2 Packet Encoder / Decoder
 * ========================================================================= */

int32_t liuqin_gpr_encode(
    uint8_t *out,
    size_t capacity,
    const LiuqinGprPacket *hdr,
    const void *payload,
    uint32_t payload_bytes
)
{
    if (!out || !hdr) return (int32_t)LIUQIN_GPR_ERR_NULL;
    if (hdr->version > LIUQIN_GPR_MAX_ACCEPTED_VERSION) return (int32_t)LIUQIN_GPR_ERR_VERSION;
    if (!valid_gpr_domain(hdr->dst_domain) || !valid_gpr_domain(hdr->src_domain)) {
        return (int32_t)LIUQIN_GPR_ERR_DOMAIN;
    }
    if (payload_bytes > LIUQIN_GPR_MAX_PAYLOAD) return (int32_t)LIUQIN_GPR_ERR_SIZE;
    if (payload_bytes > 0u && !payload) return (int32_t)LIUQIN_GPR_ERR_PAYLOAD;

    const uint32_t total = LIUQIN_GPR_HEADER_BYTES + payload_bytes;
    if (capacity < (size_t)total) return (int32_t)LIUQIN_GPR_ERR_CAPACITY;

    /* Word 0: version [3:0] | hdr_words [7:4] | packet_size [31:8] */
    const uint32_t w0 = (hdr->version & 0xFu) |
                        ((LIUQIN_GPR_HEADER_WORDS & 0xFu) << 4) |
                        ((total & 0xFFFFFFu) << 8);
    /* Word 1: dst_domain [7:0] | src_domain [15:8] | reserved [31:16] */
    const uint32_t w1 = (hdr->dst_domain & 0xFFu) |
                        ((hdr->src_domain & 0xFFu) << 8);

    put_le32(out + 0u, w0);
    put_le32(out + 4u, w1);
    put_le32(out + 8u, hdr->src_port);
    put_le32(out + 12u, hdr->dst_port);
    put_le32(out + 16u, hdr->token);
    put_le32(out + 20u, hdr->opcode);

    if (payload_bytes > 0u) {
        memcpy(out + LIUQIN_GPR_HEADER_BYTES, payload, payload_bytes);
    }
    return (int32_t)total;
}

int liuqin_gpr_decode(const uint8_t *in, size_t length, LiuqinGprPacket *out)
{
    if (!in || !out) return (int)LIUQIN_GPR_ERR_NULL;
    memset(out, 0, sizeof(*out));
    if (length < LIUQIN_GPR_HEADER_BYTES) return (int)LIUQIN_GPR_ERR_SHORT;

    const uint32_t w0 = get_le32(in + 0u);
    const uint32_t w1 = get_le32(in + 4u);

    const uint32_t version = w0 & 0xFu;
    const uint32_t hdr_words = (w0 >> 4) & 0xFu;
    const uint32_t hdr_bytes = hdr_words * 4u;
    const uint32_t pkt_size = w0 >> 8;
    const uint32_t dst_domain = w1 & 0xFFu;
    const uint32_t src_domain = (w1 >> 8) & 0xFFu;

    if (version > LIUQIN_GPR_MAX_ACCEPTED_VERSION) return (int)LIUQIN_GPR_ERR_VERSION;
    if (hdr_words < LIUQIN_GPR_HEADER_WORDS) return (int)LIUQIN_GPR_ERR_HEADER;
    if (pkt_size < hdr_bytes || pkt_size > LIUQIN_GPR_MAX_PACKET || (size_t)pkt_size > length) {
        return (int)LIUQIN_GPR_ERR_SIZE;
    }
    if (!valid_gpr_domain(dst_domain) || !valid_gpr_domain(src_domain)) {
        return (int)LIUQIN_GPR_ERR_DOMAIN;
    }

    out->version = version;
    out->header_bytes = hdr_bytes;
    out->packet_size = pkt_size;
    out->dst_domain = dst_domain;
    out->src_domain = src_domain;
    out->src_port = get_le32(in + 8u);
    out->dst_port = get_le32(in + 12u);
    out->token = get_le32(in + 16u);
    out->opcode = get_le32(in + 20u);
    out->payload_bytes = pkt_size - hdr_bytes;
    out->payload = (out->payload_bytes > 0u) ? (in + hdr_bytes) : NULL;
    return (int)LIUQIN_GPR_OK;
}

int liuqin_gpr_parse_basic_result(const LiuqinGprPacket *pkt, uint32_t *out_opcode, uint32_t *out_status)
{
    if (!pkt || !out_opcode || !out_status) return (int)LIUQIN_GPR_ERR_NULL;
    if (pkt->opcode != LIUQIN_GPR_OP_BASIC_RESULT || !pkt->payload || pkt->payload_bytes < 8u) {
        return (int)LIUQIN_GPR_ERR_PAYLOAD;
    }
    *out_opcode = get_le32(pkt->payload + 0u);
    *out_status = get_le32(pkt->payload + 4u);
    return (int)LIUQIN_GPR_OK;
}

int liuqin_gpr_parse_spf_state(const LiuqinGprPacket *pkt, uint32_t *out_ready)
{
    if (!pkt || !out_ready) return (int)LIUQIN_GPR_ERR_NULL;
    if (pkt->opcode != LIUQIN_APM_OP_RSP_SPF_STATE || !pkt->payload || pkt->payload_bytes < 4u) {
        return (int)LIUQIN_GPR_ERR_PAYLOAD;
    }
    *out_ready = get_le32(pkt->payload + 0u);
    return (int)LIUQIN_GPR_OK;
}

int liuqin_ar_dsp_address(uint64_t phys_addr, uint32_t smmu_sid, uint64_t *out_dsp_addr)
{
    if (!out_dsp_addr) return -1;
    if (phys_addr == 0ULL || (phys_addr & 0xFFFULL) != 0ULL || phys_addr > 0xFFFFFFFFULL) {
        return -1;
    }
    /* Linux q6apm-dai convention: low 4 bits of SMMU stream ID (0x1801 -> 1) in bits [35:32]. */
    const uint64_t sid_idx = (uint64_t)(smmu_sid & 0xFu);
    *out_dsp_addr = (sid_idx << 32) | (phys_addr & 0xFFFFFFFFULL);
    return 0;
}

/* =========================================================================
 * 2. SPF Graph Bring-Up Sequence Builder & Lifecycle State Machine
 * ========================================================================= */

int32_t liuqin_spf_build_get_state(uint8_t *out, size_t cap, uint32_t client_port, uint32_t token)
{
    LiuqinGprPacket hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.version = LIUQIN_GPR_WIRE_VERSION;
    hdr.dst_domain = LIUQIN_GPR_DOMAIN_ADSP;
    hdr.src_domain = LIUQIN_GPR_DOMAIN_APPS;
    hdr.src_port = client_port;
    hdr.dst_port = LIUQIN_AR_IID_APM;
    hdr.token = token;
    hdr.opcode = LIUQIN_APM_OP_GET_SPF_STATE;
    return liuqin_gpr_encode(out, cap, &hdr, NULL, 0u);
}

int32_t liuqin_spf_build_prm_clock(
    uint8_t *out,
    size_t cap,
    uint32_t client_port,
    uint32_t token,
    uint32_t clock_id,
    uint32_t rate_hz
)
{
    uint8_t payload[96];
    ArWriter w;
    w_init(&w, payload, sizeof(payload));
    const size_t cmd = w_apm_cmd_begin(&w);
    const size_t p = w_param_begin(&w, LIUQIN_AR_IID_PRM, PRM_CLK_CFG_PARAM_ID);
    w_u32(&w, 1u); /* num_clock_id */
    w_u32(&w, clock_id);
    w_u32(&w, rate_hz);
    w_u32(&w, LIUQIN_PRM_CLK_ATTR_COUPLE_NO);
    w_u32(&w, 0u); /* clk_root = default */
    w_param_end(&w, p);
    w_apm_cmd_end(&w, cmd);

    const uint32_t op = (rate_hz > 0u) ? LIUQIN_PRM_OP_REQUEST : LIUQIN_PRM_OP_RELEASE;
    return finish_gpr(out, cap, client_port, LIUQIN_AR_IID_PRM, token, op, &w);
}

int32_t liuqin_spf_build_prm_vote(
    uint8_t *out,
    size_t cap,
    uint32_t client_port,
    uint32_t token,
    uint32_t hw_core_id,
    bool enable
)
{
    uint8_t payload[64];
    ArWriter w;
    w_init(&w, payload, sizeof(payload));
    const size_t cmd = w_apm_cmd_begin(&w);
    const size_t p = w_param_begin(&w, LIUQIN_AR_IID_PRM, PRM_HW_CORE_VOTE_PARAM_ID);
    w_u32(&w, hw_core_id);
    w_u32(&w, enable ? 1u : 0u);
    w_param_end(&w, p);
    w_apm_cmd_end(&w, cmd);

    const uint32_t op = enable ? LIUQIN_PRM_OP_REQUEST : LIUQIN_PRM_OP_RELEASE;
    return finish_gpr(out, cap, client_port, LIUQIN_AR_IID_PRM, token, op, &w);
}

static bool validate_format(LiuqinSpfRole role, const LiuqinAudioFormat *fmt)
{
    if (!fmt) return false;
    if (fmt->sample_rate_hz != LIUQIN_AUDIO_DEFAULT_RATE_HZ) return false;
    if (fmt->bit_width != 16u && fmt->bit_width != 24u) return false;
    if (role == LIUQIN_SPF_ROLE_PLAYBACK_QUAD_TDM) {
        return fmt->channels == 4u && (fmt->channel_mask & 0xFu) == 0xFu;
    }
    if (role == LIUQIN_SPF_ROLE_CAPTURE_WCD9380) {
        return fmt->channels >= 1u && fmt->channels <= 4u && fmt->channel_mask != 0u;
    }
    return false;
}

int liuqin_spf_stream_init(
    LiuqinSpfStream *s,
    LiuqinSpfRole role,
    uint32_t client_port,
    const LiuqinAudioFormat *fmt
)
{
    if (!s || client_port == 0u || !validate_format(role, fmt)) return -1;
    memset(s, 0, sizeof(*s));
    s->role = role;
    s->state = LIUQIN_SPF_IDLE;
    s->format = *fmt;
    s->client_port = client_port;
    s->next_token = 1u;

    if (role == LIUQIN_SPF_ROLE_PLAYBACK_QUAD_TDM) {
        s->subgraph_id = LIUQIN_AR_SG_PLAYBACK;
        s->container_id = LIUQIN_AR_CONT_PLAYBACK;
        s->shmem_iid = LIUQIN_AR_IID_PB_SHMEM;
        s->hw_ep_iid = LIUQIN_AR_IID_PB_TDM_SINK;
    } else {
        s->subgraph_id = LIUQIN_AR_SG_CAPTURE;
        s->container_id = LIUQIN_AR_CONT_CAPTURE;
        s->shmem_iid = LIUQIN_AR_IID_CAP_SHMEM;
        s->hw_ep_iid = LIUQIN_AR_IID_CAP_CODEC_DMA;
    }
    return 0;
}

int liuqin_spf_stream_reset(LiuqinSpfStream *s)
{
    if (!s) return -1;
    if (s->state != LIUQIN_SPF_CLOSED && s->state != LIUQIN_SPF_FAULT && s->state != LIUQIN_SPF_IDLE) {
        return -1;
    }
    s->state = LIUQIN_SPF_IDLE;
    s->awaiting_reply = false;
    s->configured = false;
    s->pending_token = 0u;
    s->pending_opcode = 0u;
    s->mem_handle = 0u;
    s->mapped_dsp_addr = 0ULL;
    s->mapped_bytes = 0u;
    s->last_dsp_status = 0u;
    return 0;
}

static uint32_t alloc_token(LiuqinSpfStream *s)
{
    uint32_t tok = s->next_token++;
    if (tok == 0u) tok = s->next_token++;
    return tok;
}

static int32_t build_sg_list_cmd(LiuqinSpfStream *s, uint32_t opcode, uint8_t *out, size_t cap)
{
    uint8_t payload[64];
    ArWriter w;
    w_init(&w, payload, sizeof(payload));
    const size_t cmd = w_apm_cmd_begin(&w);
    const size_t p = w_param_begin(&w, LIUQIN_AR_IID_APM, LIUQIN_AR_PID_SG_LIST);
    w_u32(&w, 1u); /* num_sub_graphs */
    w_u32(&w, s->subgraph_id);
    w_param_end(&w, p);
    w_apm_cmd_end(&w, cmd);

    const uint32_t tok = alloc_token(s);
    const int32_t sz = finish_gpr(out, cap, s->client_port, LIUQIN_AR_IID_APM, tok, opcode, &w);
    if (sz > 0) {
        s->pending_token = tok;
        s->pending_opcode = opcode;
        s->awaiting_reply = true;
    }
    return sz;
}

int32_t liuqin_spf_build_open(LiuqinSpfStream *s, uint8_t *out, size_t cap)
{
    if (!s || !out || s->awaiting_reply) return -1;
    if (s->state != LIUQIN_SPF_IDLE && s->state != LIUQIN_SPF_CLOSED) return -1;

    uint8_t payload[LIUQIN_GPR_MAX_PAYLOAD];
    ArWriter w;
    w_init(&w, payload, sizeof(payload));
    const size_t cmd = w_apm_cmd_begin(&w);

    /* 1. SubGraph config */
    size_t p = w_param_begin(&w, LIUQIN_AR_IID_APM, LIUQIN_AR_PID_SG_CFG);
    w_u32(&w, 1u); /* num_sub_graphs */
    w_u32(&w, s->subgraph_id);
    w_u32(&w, 0u); /* num_sg_props */
    w_param_end(&w, p);

    /* 2. Container config */
    p = w_param_begin(&w, LIUQIN_AR_IID_APM, LIUQIN_AR_PID_CONTAINER_CFG);
    w_u32(&w, 1u); /* num_containers */
    w_u32(&w, s->container_id);
    w_u32(&w, 0u); /* num_cont_props */
    w_param_end(&w, p);

    /* 3. Module list */
    p = w_param_begin(&w, LIUQIN_AR_IID_APM, LIUQIN_AR_PID_MODULE_LIST);
    w_u32(&w, 1u); /* num_module_lists */
    w_u32(&w, s->subgraph_id);
    w_u32(&w, s->container_id);
    if (s->role == LIUQIN_SPF_ROLE_PLAYBACK_QUAD_TDM) {
        w_u32(&w, 3u); /* WR_SHMEM -> MFC -> TDM_SINK */
        w_u32(&w, LIUQIN_AR_MOD_WR_SHMEM_EP);
        w_u32(&w, LIUQIN_AR_IID_PB_SHMEM);
        w_u32(&w, LIUQIN_AR_MOD_MFC);
        w_u32(&w, LIUQIN_AR_IID_PB_MFC);
        w_u32(&w, LIUQIN_AR_MOD_TDM_SINK);
        w_u32(&w, LIUQIN_AR_IID_PB_TDM_SINK);
    } else {
        w_u32(&w, 2u); /* CODEC_DMA_SOURCE -> RD_SHMEM */
        w_u32(&w, LIUQIN_AR_MOD_CODEC_DMA_SOURCE);
        w_u32(&w, LIUQIN_AR_IID_CAP_CODEC_DMA);
        w_u32(&w, LIUQIN_AR_MOD_RD_SHMEM_EP);
        w_u32(&w, LIUQIN_AR_IID_CAP_SHMEM);
    }
    w_param_end(&w, p);

    /* 4. Module connections */
    p = w_param_begin(&w, LIUQIN_AR_IID_APM, LIUQIN_AR_PID_MODULE_CONN);
    if (s->role == LIUQIN_SPF_ROLE_PLAYBACK_QUAD_TDM) {
        w_u32(&w, 2u);
        w_u32(&w, LIUQIN_AR_IID_PB_SHMEM);
        w_u32(&w, AR_PORT_OUT_DEFAULT);
        w_u32(&w, LIUQIN_AR_IID_PB_MFC);
        w_u32(&w, AR_PORT_IN_DEFAULT);
        w_u32(&w, LIUQIN_AR_IID_PB_MFC);
        w_u32(&w, AR_PORT_OUT_DEFAULT);
        w_u32(&w, LIUQIN_AR_IID_PB_TDM_SINK);
        w_u32(&w, AR_PORT_IN_DEFAULT);
    } else {
        w_u32(&w, 1u);
        w_u32(&w, LIUQIN_AR_IID_CAP_CODEC_DMA);
        w_u32(&w, AR_PORT_OUT_DEFAULT);
        w_u32(&w, LIUQIN_AR_IID_CAP_SHMEM);
        w_u32(&w, AR_PORT_IN_DEFAULT);
    }
    w_param_end(&w, p);
    w_apm_cmd_end(&w, cmd);

    const uint32_t tok = alloc_token(s);
    const int32_t sz = finish_gpr(out, cap, s->client_port, LIUQIN_AR_IID_APM, tok, LIUQIN_APM_OP_GRAPH_OPEN, &w);
    if (sz > 0) {
        s->pending_token = tok;
        s->pending_opcode = LIUQIN_APM_OP_GRAPH_OPEN;
        s->awaiting_reply = true;
    }
    return sz;
}

int32_t liuqin_spf_build_configure(LiuqinSpfStream *s, uint8_t *out, size_t cap)
{
    if (!s || !out || s->awaiting_reply || s->state != LIUQIN_SPF_OPENED) return -1;

    uint8_t payload[LIUQIN_GPR_MAX_PAYLOAD];
    ArWriter w;
    w_init(&w, payload, sizeof(payload));
    const size_t cmd = w_apm_cmd_begin(&w);

    if (s->role == LIUQIN_SPF_ROLE_PLAYBACK_QUAD_TDM) {
        /* Exact liuqin Tertiary TDM config verified from linux-sm8450-liuqin audioreach.c */
        size_t p = w_param_begin(&w, s->hw_ep_iid, LIUQIN_AR_PID_TDM_INTF_CFG);
        w_u32(&w, LIUQIN_AR_LPAIF_TYPE_LPAIF);
        w_u32(&w, LIUQIN_AR_TDM_INTF_TERTIARY);
        w_u16(&w, 1u); /* sync_src = internal */
        w_u16(&w, 1u); /* ctrl_data_out_enable = 1 */
        w_u32(&w, s->format.channel_mask & 0xFu); /* 0x0f for slots 0..3 */
        w_u16(&w, 4u); /* nslots_per_frame */
        w_u16(&w, 32u); /* slot_width */
        w_u16(&w, 0u); /* sync_mode = short */
        w_u16(&w, 0u); /* ctrl_invert_sync_pulse */
        w_u16(&w, 1u); /* ctrl_sync_data_delay = 1 (DSP_A) */
        w_u16(&w, 0u); /* reserved */
        w_param_end(&w, p);
    } else {
        /* Exact liuqin WCD9380 TX_CODEC_DMA_TX_3 config */
        size_t p = w_param_begin(&w, s->hw_ep_iid, LIUQIN_AR_PID_CODEC_DMA_INTF_CFG);
        w_u32(&w, LIUQIN_AR_LPAIF_TYPE_RXTX);
        w_u32(&w, LIUQIN_AR_CODEC_DMA_TX3);
        w_u32(&w, s->format.channel_mask);
        w_param_end(&w, p);
    }

    /* Hardware endpoint media format (PARAM_ID_HW_EP_MF_CFG) */
    size_t p_mf = w_param_begin(&w, s->hw_ep_iid, LIUQIN_AR_PID_HW_EP_MF_CFG);
    w_u32(&w, s->format.sample_rate_hz);
    w_u16(&w, s->format.bit_width);
    w_u16(&w, s->format.channels);
    w_u32(&w, LIUQIN_AR_DATA_FMT_FIXED_POINT);
    w_param_end(&w, p_mf);

    /* Hardware endpoint frame size factor = 1 (PARAM_ID_HW_EP_FRAME_SIZE_FACTOR) */
    size_t p_fs = w_param_begin(&w, s->hw_ep_iid, LIUQIN_AR_PID_HW_EP_FRAME_SIZE);
    w_u32(&w, 1u);
    w_param_end(&w, p_fs);

    w_apm_cmd_end(&w, cmd);

    const uint32_t tok = alloc_token(s);
    const int32_t sz = finish_gpr(out, cap, s->client_port, LIUQIN_AR_IID_APM, tok, LIUQIN_APM_OP_SET_CFG, &w);
    if (sz > 0) {
        s->pending_token = tok;
        s->pending_opcode = LIUQIN_APM_OP_SET_CFG;
        s->awaiting_reply = true;
    }
    return sz;
}

int32_t liuqin_spf_build_mem_map(
    LiuqinSpfStream *s,
    uint64_t phys_addr,
    uint32_t bytes,
    uint8_t *out,
    size_t cap
)
{
    if (!s || !out || s->awaiting_reply || bytes == 0u || (bytes & 0xFFFu) != 0u) return -1;
    if (s->state != LIUQIN_SPF_OPENED && s->state != LIUQIN_SPF_PREPARED) return -1;

    uint64_t dsp_addr = 0ULL;
    if (liuqin_ar_dsp_address(phys_addr, LIUQIN_Q6APM_SMMU_SID, &dsp_addr) != 0) return -1;

    uint8_t payload[64];
    ArWriter w;
    w_init(&w, payload, sizeof(payload));
    w_u32(&w, 0u); /* mem_pool_id = 0 (default) */
    w_u32(&w, 1u); /* num_regions = 1 */
    w_u32(&w, 0u); /* property_flag = 0 (physical) */
    w_u32(&w, 0u); /* reserved */
    w_u32(&w, (uint32_t)(dsp_addr & 0xFFFFFFFFULL));
    w_u32(&w, (uint32_t)(dsp_addr >> 32));
    w_u32(&w, bytes);
    w_u32(&w, 0u); /* reserved */

    const uint32_t tok = alloc_token(s);
    const int32_t sz = finish_gpr(out, cap, s->client_port, LIUQIN_AR_IID_APM, tok, LIUQIN_APM_OP_MEM_MAP, &w);
    if (sz > 0) {
        s->mapped_dsp_addr = dsp_addr;
        s->mapped_bytes = bytes;
        s->pending_token = tok;
        s->pending_opcode = LIUQIN_APM_OP_MEM_MAP;
        s->awaiting_reply = true;
    }
    return sz;
}

int32_t liuqin_spf_build_mem_unmap(LiuqinSpfStream *s, uint8_t *out, size_t cap)
{
    if (!s || !out || s->awaiting_reply || s->mem_handle == 0u) return -1;
    if (s->state == LIUQIN_SPF_RUNNING) return -1;

    uint8_t payload[16];
    ArWriter w;
    w_init(&w, payload, sizeof(payload));
    w_u32(&w, s->mem_handle);

    const uint32_t tok = alloc_token(s);
    const int32_t sz = finish_gpr(out, cap, s->client_port, LIUQIN_AR_IID_APM, tok, LIUQIN_APM_OP_MEM_UNMAP, &w);
    if (sz > 0) {
        s->pending_token = tok;
        s->pending_opcode = LIUQIN_APM_OP_MEM_UNMAP;
        s->awaiting_reply = true;
    }
    return sz;
}

int32_t liuqin_spf_build_prepare(LiuqinSpfStream *s, uint8_t *out, size_t cap)
{
    if (!s || !out || s->awaiting_reply || s->state != LIUQIN_SPF_OPENED || !s->configured) return -1;
    return build_sg_list_cmd(s, LIUQIN_APM_OP_GRAPH_PREPARE, out, cap);
}

int32_t liuqin_spf_build_start(LiuqinSpfStream *s, uint8_t *out, size_t cap)
{
    if (!s || !out || s->awaiting_reply) return -1;
    if (s->state != LIUQIN_SPF_PREPARED && s->state != LIUQIN_SPF_STOPPED) return -1;
    return build_sg_list_cmd(s, LIUQIN_APM_OP_GRAPH_START, out, cap);
}

int32_t liuqin_spf_build_stop(LiuqinSpfStream *s, uint8_t *out, size_t cap)
{
    if (!s || !out || s->awaiting_reply || s->state != LIUQIN_SPF_RUNNING) return -1;
    return build_sg_list_cmd(s, LIUQIN_APM_OP_GRAPH_STOP, out, cap);
}

int32_t liuqin_spf_build_close(LiuqinSpfStream *s, uint8_t *out, size_t cap)
{
    if (!s || !out || s->awaiting_reply) return -1;
    if (s->state != LIUQIN_SPF_STOPPED && s->state != LIUQIN_SPF_PREPARED && s->state != LIUQIN_SPF_OPENED) {
        return -1;
    }
    return build_sg_list_cmd(s, LIUQIN_APM_OP_GRAPH_CLOSE, out, cap);
}

int32_t liuqin_spf_build_data_write(
    LiuqinSpfStream *s,
    uint32_t offset_bytes,
    uint32_t data_bytes,
    uint8_t *out,
    size_t cap
)
{
    if (!s || !out || s->role != LIUQIN_SPF_ROLE_PLAYBACK_QUAD_TDM) return -1;
    if (s->state != LIUQIN_SPF_RUNNING || s->mem_handle == 0u || data_bytes == 0u) return -1;
    if (offset_bytes > s->mapped_bytes || data_bytes > s->mapped_bytes - offset_bytes) return -1;

    const uint64_t addr = s->mapped_dsp_addr + (uint64_t)offset_bytes;
    uint8_t payload[48];
    ArWriter w;
    w_init(&w, payload, sizeof(payload));
    w_u32(&w, (uint32_t)(addr & 0xFFFFFFFFULL));
    w_u32(&w, (uint32_t)(addr >> 32));
    w_u32(&w, s->mem_handle);
    w_u32(&w, data_bytes);
    w_u32(&w, 0u); /* timestamp_lsw */
    w_u32(&w, 0u); /* timestamp_msw */
    w_u32(&w, 0u); /* flags */
    w_u32(&w, 0u); /* md_buf_addr_lsw */
    w_u32(&w, 0u); /* md_buf_addr_msw */
    w_u32(&w, 0u); /* md_mem_map_handle */
    w_u32(&w, 0u); /* md_buf_size */

    const uint32_t tok = alloc_token(s);
    return finish_gpr(out, cap, s->client_port, s->shmem_iid, tok, LIUQIN_DATA_OP_WRITE_V2, &w);
}

int32_t liuqin_spf_build_data_read(
    LiuqinSpfStream *s,
    uint32_t offset_bytes,
    uint32_t data_bytes,
    uint8_t *out,
    size_t cap
)
{
    if (!s || !out || s->role != LIUQIN_SPF_ROLE_CAPTURE_WCD9380) return -1;
    if (s->state != LIUQIN_SPF_RUNNING || s->mem_handle == 0u || data_bytes == 0u) return -1;
    if (offset_bytes > s->mapped_bytes || data_bytes > s->mapped_bytes - offset_bytes) return -1;

    const uint64_t addr = s->mapped_dsp_addr + (uint64_t)offset_bytes;
    uint8_t payload[32];
    ArWriter w;
    w_init(&w, payload, sizeof(payload));
    w_u32(&w, (uint32_t)(addr & 0xFFFFFFFFULL));
    w_u32(&w, (uint32_t)(addr >> 32));
    w_u32(&w, s->mem_handle);
    w_u32(&w, data_bytes);
    w_u32(&w, 0u); /* md_buf_addr_lsw */
    w_u32(&w, 0u); /* md_buf_addr_msw */
    w_u32(&w, 0u); /* md_mem_map_handle */
    w_u32(&w, 0u); /* md_buf_size */

    const uint32_t tok = alloc_token(s);
    return finish_gpr(out, cap, s->client_port, s->shmem_iid, tok, LIUQIN_DATA_OP_READ_V2, &w);
}

int liuqin_spf_handle_response(LiuqinSpfStream *s, const uint8_t *in, size_t len)
{
    if (!s || !in) return -1;
    LiuqinGprPacket pkt;
    const int rc = liuqin_gpr_decode(in, len, &pkt);
    if (rc != (int)LIUQIN_GPR_OK) return rc;

    /* Ignore packets not addressed to this stream's port or not from ADSP. */
    if (pkt.src_domain != LIUQIN_GPR_DOMAIN_ADSP ||
        pkt.dst_domain != LIUQIN_GPR_DOMAIN_APPS ||
        pkt.dst_port != s->client_port) {
        return 0;
    }
    if (!s->awaiting_reply || pkt.token != s->pending_token) {
        return 0;
    }

    if (s->pending_opcode == LIUQIN_APM_OP_MEM_MAP && pkt.opcode == LIUQIN_APM_OP_RSP_MEM_MAP) {
        if (!pkt.payload || pkt.payload_bytes < 4u) return (int)LIUQIN_GPR_ERR_PAYLOAD;
        const uint32_t handle = get_le32(pkt.payload);
        s->awaiting_reply = false;
        if (handle == 0u) {
            s->state = LIUQIN_SPF_FAULT;
            s->last_dsp_status = 1u;
            return -1;
        }
        s->mem_handle = handle;
        s->last_dsp_status = 0u;
        return 1;
    }

    uint32_t res_op = 0u;
    uint32_t status = 0u;
    if (liuqin_gpr_parse_basic_result(&pkt, &res_op, &status) != (int)LIUQIN_GPR_OK) {
        return 0;
    }
    if (res_op != s->pending_opcode) return 0;

    s->awaiting_reply = false;
    s->last_dsp_status = status;
    if (status != 0u) {
        s->state = LIUQIN_SPF_FAULT;
        return -1;
    }

    switch (s->pending_opcode) {
    case LIUQIN_APM_OP_GRAPH_OPEN:
        s->state = LIUQIN_SPF_OPENED;
        s->configured = false;
        break;
    case LIUQIN_APM_OP_SET_CFG:
        s->configured = true;
        break;
    case LIUQIN_APM_OP_MEM_UNMAP:
        s->mem_handle = 0u;
        s->mapped_dsp_addr = 0ULL;
        s->mapped_bytes = 0u;
        break;
    case LIUQIN_APM_OP_GRAPH_PREPARE:
        s->state = LIUQIN_SPF_PREPARED;
        break;
    case LIUQIN_APM_OP_GRAPH_START:
        s->state = LIUQIN_SPF_RUNNING;
        break;
    case LIUQIN_APM_OP_GRAPH_STOP:
        s->state = LIUQIN_SPF_STOPPED;
        break;
    case LIUQIN_APM_OP_GRAPH_CLOSE:
        s->state = LIUQIN_SPF_CLOSED;
        s->configured = false;
        break;
    default:
        return -1;
    }
    return 1;
}

/* =========================================================================
 * 3. 19.2 MHz QTimer Real-Time Audio Ring-Buffer Pacing & Watermarks
 * ========================================================================= */

uint64_t liuqin_qtimer_frames_to_ticks(uint64_t frames, uint32_t sample_rate_hz, uint64_t qtimer_hz)
{
    if (sample_rate_hz == 0u || qtimer_hz == 0ULL) return 0ULL;
    const uint64_t rate = (uint64_t)sample_rate_hz;
    const uint64_t whole_sec = frames / rate;
    const uint64_t rem_frames = frames % rate;
    const uint64_t ticks_per_frame = qtimer_hz / rate;
    const uint64_t ticks_rem = qtimer_hz % rate;
    /* Overflow-free exact floor((frames * qtimer_hz) / sample_rate_hz).
     * At 19.2 MHz & 48 kHz: ticks_per_frame = 400, ticks_rem = 0 (exact). */
    return whole_sec * qtimer_hz +
           rem_frames * ticks_per_frame +
           (rem_frames * ticks_rem) / rate;
}

uint64_t liuqin_qtimer_ticks_to_frames(uint64_t ticks, uint32_t sample_rate_hz, uint64_t qtimer_hz)
{
    if (sample_rate_hz == 0u || qtimer_hz == 0ULL) return 0ULL;
    const uint64_t rate = (uint64_t)sample_rate_hz;
    const uint64_t whole_sec = ticks / qtimer_hz;
    const uint64_t rem_ticks = ticks % qtimer_hz;
    return whole_sec * rate + (rem_ticks * rate) / qtimer_hz;
}

int liuqin_rt_pacer_init(
    LiuqinRtAudioPacer *p,
    uint64_t start_ticks,
    uint64_t qtimer_hz,
    uint32_t sample_rate_hz,
    uint32_t ring_frames,
    uint32_t period_frames,
    uint32_t low_watermark_frames,
    uint32_t high_watermark_frames
)
{
    if (!p || qtimer_hz == 0ULL || sample_rate_hz == 0u || period_frames == 0u || ring_frames == 0u) {
        return -1;
    }
    if ((ring_frames % period_frames) != 0u) return -1;
    if (low_watermark_frames >= high_watermark_frames || high_watermark_frames > ring_frames) {
        return -1;
    }

    memset(p, 0, sizeof(*p));
    p->qtimer_hz = qtimer_hz;
    p->sample_rate_hz = sample_rate_hz;
    p->ring_frames = ring_frames;
    p->period_frames = period_frames;
    p->low_watermark_frames = low_watermark_frames;
    p->high_watermark_frames = high_watermark_frames;
    p->anchor_ticks = start_ticks;
    p->zero_anchor_ticks = start_ticks;
    p->zero_anchor_frames = 0ULL;
    /* Cap zero-timestamp wrap slew to 25% of one period (prevents sudden HAL jumps). */
    const uint64_t period_ticks = liuqin_qtimer_frames_to_ticks(period_frames, sample_rate_hz, qtimer_hz);
    p->max_wrap_step_ticks = period_ticks >= 4ULL ? (period_ticks / 4ULL) : 1ULL;
    return 0;
}

uint64_t liuqin_rt_pacer_deadline_for_period(const LiuqinRtAudioPacer *p, uint64_t period_idx)
{
    if (!p) return 0ULL;
    const uint64_t frames = period_idx * (uint64_t)p->period_frames;
    return p->anchor_ticks + liuqin_qtimer_frames_to_ticks(frames, p->sample_rate_hz, p->qtimer_hz);
}

uint64_t liuqin_rt_pacer_next_deadline(const LiuqinRtAudioPacer *p)
{
    if (!p) return 0ULL;
    return liuqin_rt_pacer_deadline_for_period(p, p->period_index + 1ULL);
}

uint32_t liuqin_rt_pacer_check_watermarks(
    const LiuqinRtAudioPacer *p,
    uint64_t producer_frames,
    uint32_t *out_buffered_frames
)
{
    if (!p) {
        if (out_buffered_frames) *out_buffered_frames = 0u;
        return (uint32_t)LIUQIN_RT_UNDERRUN;
    }
    if (producer_frames < p->consumer_frames) {
        if (out_buffered_frames) *out_buffered_frames = 0u;
        return (uint32_t)LIUQIN_RT_UNDERRUN;
    }
    const uint64_t delta = producer_frames - p->consumer_frames;
    if (delta > (uint64_t)p->ring_frames) {
        if (out_buffered_frames) *out_buffered_frames = p->ring_frames;
        return (uint32_t)LIUQIN_RT_OVERRUN;
    }
    const uint32_t buffered = (uint32_t)delta;
    if (out_buffered_frames) *out_buffered_frames = buffered;

    uint32_t flags = (uint32_t)LIUQIN_RT_OK;
    if (buffered < p->low_watermark_frames) flags |= (uint32_t)LIUQIN_RT_UNDERRUN;
    if (buffered > p->high_watermark_frames) flags |= (uint32_t)LIUQIN_RT_OVERRUN;
    return flags;
}

uint32_t liuqin_rt_pacer_step(
    LiuqinRtAudioPacer *p,
    uint64_t now_ticks,
    uint64_t producer_frames
)
{
    if (!p) return (uint32_t)LIUQIN_RT_UNDERRUN;

    const uint64_t next_idx = p->period_index + 1ULL;
    const uint64_t expected_ticks = liuqin_rt_pacer_deadline_for_period(p, next_idx);
    const uint64_t period_ticks = liuqin_qtimer_frames_to_ticks(p->period_frames, p->sample_rate_hz, p->qtimer_hz);

    uint32_t flags = liuqin_rt_pacer_check_watermarks(p, producer_frames, NULL);
    if ((flags & (uint32_t)LIUQIN_RT_UNDERRUN) != 0u) ++p->underrun_count;
    if ((flags & (uint32_t)LIUQIN_RT_OVERRUN) != 0u) ++p->overrun_count;

    const int64_t err = (int64_t)(now_ticks - expected_ticks);
    p->last_error_ticks = err;
    const uint64_t abs_err = (err < 0) ? (uint64_t)(-err) : (uint64_t)err;
    if (abs_err > p->max_jitter_ticks) p->max_jitter_ticks = abs_err;
    if (err > 0 && (uint64_t)err > period_ticks) {
        flags |= (uint32_t)LIUQIN_RT_LATE_WAKE;
        ++p->late_wake_count;
    }

    /* Track minimum offset within current zero-timestamp wrap window (Sm8750AudioDevice pattern). */
    const uint64_t rel_frames = (p->consumer_frames + (uint64_t)p->period_frames) - p->zero_anchor_frames;
    const uint64_t zero_expected = p->zero_anchor_ticks +
                                   liuqin_qtimer_frames_to_ticks(rel_frames, p->sample_rate_hz, p->qtimer_hz);
    const int64_t wrap_err = (int64_t)(now_ticks - zero_expected);
    if (!p->wrap_has_sample || wrap_err < p->wrap_min_error_ticks) {
        p->wrap_min_error_ticks = wrap_err;
        p->wrap_has_sample = true;
    }

    const uint64_t before_wraps = p->consumer_frames / (uint64_t)p->ring_frames;
    p->period_index = next_idx;
    p->consumer_frames += (uint64_t)p->period_frames;
    const uint64_t after_wraps = p->consumer_frames / (uint64_t)p->ring_frames;

    if (after_wraps != before_wraps) {
        const uint64_t wrap_ticks = liuqin_qtimer_frames_to_ticks(p->ring_frames, p->sample_rate_hz, p->qtimer_hz);
        int64_t adjust = p->wrap_min_error_ticks / 4;
        const int64_t cap = (int64_t)p->max_wrap_step_ticks;
        if (adjust > cap) adjust = cap;
        else if (adjust < -cap) adjust = -cap;

        p->zero_anchor_ticks = (uint64_t)((int64_t)(p->zero_anchor_ticks + wrap_ticks) + adjust);
        p->zero_anchor_frames = after_wraps * (uint64_t)p->ring_frames;
        p->wrap_count = after_wraps;
        p->wrap_has_sample = false;
        p->wrap_min_error_ticks = 0;
        flags |= (uint32_t)LIUQIN_RT_WRAPPED;
    }

    return flags;
}
