/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Qualcomm SM8475 (Xiaomi Pad 6 Pro / liuqin) ADSP AudioReach GPR v2 Codec,
 * SPF Playback & WCD9380 Capture Graph Sequencer, and 19.2 MHz QTimer
 * Real-Time Ring-Buffer Pacer.
 *
 * Pure C11 interface: zero dynamic allocation, zero floating point,
 * -Wall -Wextra -Werror clean under Linux host clang/gcc and
 * arm64e-apple-ios27.0 -mkernel.
 *
 * Verified SM8475 / liuqin hardware facts (sm8450.dtsi + sm8475-xiaomi-liuqin.dts):
 *   - ADSP PAS1: remoteproc@0x03000000, carveout 0x9FD00000 + 0x03100000 (49 MiB),
 *     firmware "qcom/sm8475/liuqin/adsp.mbn", GLINK channel "adsp_apps".
 *   - q6apmdai Apps SMMU stream ID: 0x1801 (low nibble 1 encoded in DSP mem addr).
 *   - Playback DAI: TERTIARY_TDM_RX_0 (LPAIF=0, intf_idx=2, 4x32-bit slots mask 0x0f,
 *     48 kHz, 16/24-bit, DSP_A 1-bit delay, PRM clock TER_TDM_IBIT=0x204 @ 6.144 MHz).
 *   - Capture DAI: TX_CODEC_DMA_TX_3 (LPAIF_RXTX=1, intf_index=4) from WCD9380
 *     (reset TLMM gpio43 active-low, MICBIAS1..4=2.75V, swr1@0x03210000 wcd9380-rx@0,4,
 *      swr2@0x033b0000 wcd9380-tx@0,3 tx-port-mapping=<1 1 2 3>, AMIC1->ADC1->SWR_MIC0).
 *   - QTimer / ARM CNTPCT_EL0 frequency: 19,200,000 Hz (400 ticks/frame @ 48 kHz exact).
 */
#ifndef LIUQIN_AUDIO_REACH_H
#define LIUQIN_AUDIO_REACH_H

#include <stddef.h>
#include <stdint.h>
#ifndef __cplusplus
#include <stdbool.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * SM8475 / liuqin ADSP, LPASS & WCD9380 Verified Hardware Constants
 * ========================================================================= */

#define LIUQIN_ADSP_PAS_BASE                0x03000000ULL
#define LIUQIN_ADSP_PAS_SIZE                0x00010000u
#define LIUQIN_ADSP_PAS_ID                  1u
#define LIUQIN_ADSP_CARVEOUT_BASE           0x9FD00000ULL
#define LIUQIN_ADSP_CARVEOUT_SIZE           0x03100000u   /* 49 MiB */
#define LIUQIN_Q6APM_SMMU_SID               0x1801u       /* sm8450.dtsi q6apmdai */
#define LIUQIN_GLINK_AUDIO_CHANNEL          "adsp_apps"

/* LPASS audio macros & SoundWire masters (verified from sm8450.dtsi) */
#define LIUQIN_RXMACRO_BASE                 0x03200000ULL
#define LIUQIN_SWR1_RX_BASE                 0x03210000ULL /* GIC_SPI 155, wcd9380-rx@0,4 */
#define LIUQIN_TXMACRO_BASE                 0x03220000ULL
#define LIUQIN_SWR2_TX_BASE                 0x033B0000ULL /* GIC_SPI 496/520, wcd9380-tx@0,3 */
#define LIUQIN_VAMACRO_BASE                 0x033F0000ULL
#define LIUQIN_LPASS_TLMM_BASE              0x03440000ULL
#define LIUQIN_WCD9380_RESET_GPIO           43u           /* TLMM gpio43 active-low */
#define LIUQIN_WCD9380_MICBIAS_UV           2750000u
#define LIUQIN_WCD9380_DEFAULT_CH_MASK      0x01u         /* AMIC1 -> ADC1 -> TX SWR_INPUT0 */

/* ARM Architected QTimer (CNTPCT_EL0 / mach_absolute_time) */
#define LIUQIN_QTIMER_HZ                    19200000ULL

/* =========================================================================
 * AudioReach GPR v2 Wire Protocol Constants
 *
 * NOTE: Qualcomm AudioReach GPR is the v2 successor to APR v1 and uses
 * DATA_CMD_*_V2 buffer opcodes. Per Linux include/linux/soc/qcom/apr.h
 * and drivers/soc/qcom/apr.c, the 4-bit wire version field is 0 (with
 * remote versions <= 1 accepted) and the base header is 6 x 32-bit words
 * (24 bytes, little-endian).
 * ========================================================================= */

#define LIUQIN_GPR_WIRE_VERSION             0u
#define LIUQIN_GPR_MAX_ACCEPTED_VERSION     1u
#define LIUQIN_GPR_HEADER_WORDS             6u
#define LIUQIN_GPR_HEADER_BYTES             24u
#define LIUQIN_GPR_MAX_PACKET               512u
#define LIUQIN_GPR_MAX_PAYLOAD              (LIUQIN_GPR_MAX_PACKET - LIUQIN_GPR_HEADER_BYTES)

/* GPR Domains */
#define LIUQIN_GPR_DOMAIN_MODEM             1u
#define LIUQIN_GPR_DOMAIN_ADSP              2u
#define LIUQIN_GPR_DOMAIN_APPS              3u
#define LIUQIN_GPR_DOMAIN_SDSP              4u

/* Well-known ADSP Static Module Instance IDs / Ports */
#define LIUQIN_AR_IID_APM                   1u
#define LIUQIN_AR_IID_PRM                   2u
#define LIUQIN_AR_DEFAULT_CLIENT_PORT       0x2001u

/* GPR / APM / PRM / Data Opcodes */
#define LIUQIN_GPR_OP_BASIC_RESULT          0x02001005u
#define LIUQIN_APM_OP_GRAPH_OPEN            0x01001000u
#define LIUQIN_APM_OP_GRAPH_PREPARE         0x01001001u
#define LIUQIN_APM_OP_GRAPH_START           0x01001002u
#define LIUQIN_APM_OP_GRAPH_STOP            0x01001003u
#define LIUQIN_APM_OP_GRAPH_CLOSE           0x01001004u
#define LIUQIN_APM_OP_SET_CFG               0x01001006u
#define LIUQIN_APM_OP_GET_SPF_STATE         0x01001021u
#define LIUQIN_APM_OP_RSP_SPF_STATE         0x02001007u
#define LIUQIN_APM_OP_MEM_MAP               0x03001002u
#define LIUQIN_APM_OP_RSP_MEM_MAP           0x03001003u
#define LIUQIN_APM_OP_MEM_UNMAP             0x03001004u
#define LIUQIN_DATA_OP_WRITE_V2             0x04001000u
#define LIUQIN_DATA_OP_WRITE_DONE_V2        0x05001000u
#define LIUQIN_DATA_OP_READ_V2              0x04001002u
#define LIUQIN_DATA_OP_READ_DONE_V2         0x05001002u
#define LIUQIN_PRM_OP_REQUEST               0x0100100Fu
#define LIUQIN_PRM_OP_RELEASE               0x01001010u
#define LIUQIN_PRM_OP_REQUEST_DONE          0x02001002u
#define LIUQIN_PRM_OP_RELEASE_DONE          0x02001003u

/* SPF Module IDs (verified from Linux audioreach.h) */
#define LIUQIN_AR_MOD_WR_SHMEM_EP           0x07001000u
#define LIUQIN_AR_MOD_RD_SHMEM_EP           0x07001001u
#define LIUQIN_AR_MOD_PCM_DEC               0x07001004u
#define LIUQIN_AR_MOD_PCM_ENC               0x07001005u
#define LIUQIN_AR_MOD_PCM_CNV               0x07001003u
#define LIUQIN_AR_MOD_TDM_SINK              0x0700100Eu
#define LIUQIN_AR_MOD_MFC                   0x07001015u
#define LIUQIN_AR_MOD_CODEC_DMA_SOURCE      0x07001024u

/* SPF Parameter IDs (verified from Linux audioreach.h & audioreach.c) */
#define LIUQIN_AR_PID_CONTAINER_CFG         0x08001000u
#define LIUQIN_AR_PID_SG_CFG                0x08001001u
#define LIUQIN_AR_PID_MODULE_LIST           0x08001002u
#define LIUQIN_AR_PID_MODULE_PROP           0x08001003u
#define LIUQIN_AR_PID_MODULE_CONN           0x08001004u
#define LIUQIN_AR_PID_SG_LIST               0x08001005u
#define LIUQIN_AR_PID_HW_EP_MF_CFG          0x08001017u
#define LIUQIN_AR_PID_HW_EP_FRAME_SIZE      0x08001018u
#define LIUQIN_AR_PID_TDM_INTF_CFG          0x0800101Bu
#define LIUQIN_AR_PID_CODEC_DMA_INTF_CFG    0x08001063u

/* PRM Clock & HW Core IDs (verified from Linux q6afe.h & q6prm.h) */
#define LIUQIN_PRM_CLK_TER_TDM_IBIT         0x0204u       /* Tertiary TDM internal BCLK */
#define LIUQIN_PRM_CLK_TX_CORE_MCLK         0x030Cu       /* TX/VA macro MCLK (19.2 MHz) */
#define LIUQIN_PRM_CLK_RX_CORE_TX_MCLK      0x0312u
#define LIUQIN_PRM_CLK_RX_CORE_MCLK2_2X     0x0318u
#define LIUQIN_PRM_CLK_ATTR_COUPLE_NO       1u
#define LIUQIN_PRM_HW_CORE_LPASS            1u
#define LIUQIN_PRM_HW_CORE_DCODEC           2u

/* AudioReach TDM & CODEC_DMA hardware interface indices for liuqin */
#define LIUQIN_AR_LPAIF_TYPE_LPAIF          0u
#define LIUQIN_AR_LPAIF_TYPE_RXTX           1u
#define LIUQIN_AR_TDM_INTF_TERTIARY         2u            /* TERTIARY_TDM_RX_0 */
#define LIUQIN_AR_CODEC_DMA_TX3             4u            /* TX_CODEC_DMA_TX_3 (TX0=1..TX3=4) */
#define LIUQIN_AR_DATA_FMT_FIXED_POINT      1u

/* Static SubGraph & Module Instance IDs for liuqin playback & capture graphs
 * (Placeholder IDs aligned with AudioReach conventions; verify against on-device
 *  Xiaomi-Pad-6-Pro-tplg.bin / ACDB once extracted from unlocked hardware.) */
#define LIUQIN_AR_SG_PLAYBACK               0x4001u
#define LIUQIN_AR_CONT_PLAYBACK             0x5001u
#define LIUQIN_AR_IID_PB_SHMEM              0x6001u
#define LIUQIN_AR_IID_PB_MFC                0x6002u
#define LIUQIN_AR_IID_PB_TDM_SINK           0x6003u

#define LIUQIN_AR_SG_CAPTURE                0x4011u
#define LIUQIN_AR_CONT_CAPTURE              0x5011u
#define LIUQIN_AR_IID_CAP_CODEC_DMA         0x6011u
#define LIUQIN_AR_IID_CAP_SHMEM             0x6012u

/* =========================================================================
 * 1. GPR v2 Packet Encoder / Decoder
 * ========================================================================= */

typedef enum {
    LIUQIN_GPR_OK           =  0,
    LIUQIN_GPR_ERR_NULL     = -1,
    LIUQIN_GPR_ERR_SHORT    = -2,
    LIUQIN_GPR_ERR_VERSION  = -3,
    LIUQIN_GPR_ERR_HEADER   = -4,
    LIUQIN_GPR_ERR_SIZE     = -5,
    LIUQIN_GPR_ERR_DOMAIN   = -6,
    LIUQIN_GPR_ERR_CAPACITY = -7,
    LIUQIN_GPR_ERR_PAYLOAD  = -8,
} LiuqinGprError;

typedef struct {
    uint32_t version;
    uint32_t header_bytes;
    uint32_t packet_size;
    uint32_t dst_domain;
    uint32_t src_domain;
    uint32_t src_port;
    uint32_t dst_port;
    uint32_t token;
    uint32_t opcode;
    const uint8_t *payload;
    uint32_t payload_bytes;
} LiuqinGprPacket;

/* Encodes GPR header + payload into out[0..capacity).
 * Returns encoded packet byte count (>= 24) on success, or negative LiuqinGprError. */
int32_t liuqin_gpr_encode(
    uint8_t *out,
    size_t capacity,
    const LiuqinGprPacket *hdr,
    const void *payload,
    uint32_t payload_bytes
);

/* Decodes and strictly bounds-checks a received GPR packet in in[0..length).
 * Returns LIUQIN_GPR_OK (0) on success, or negative LiuqinGprError. */
int liuqin_gpr_decode(const uint8_t *in, size_t length, LiuqinGprPacket *out);

/* Extracts {opcode, status} from GPR_OP_BASIC_RESULT (0x02001005). Returns 0 or negative error. */
int liuqin_gpr_parse_basic_result(const LiuqinGprPacket *pkt, uint32_t *out_opcode, uint32_t *out_status);

/* Extracts {ready} from APM_CMD_RSP_GET_SPF_STATE (0x02001007). Returns 0 or negative error. */
int liuqin_gpr_parse_spf_state(const LiuqinGprPacket *pkt, uint32_t *out_ready);

/* Encodes a 32-bit physical buffer address with SMMU stream index in bits [35:32].
 * Fails (-1) if phys_addr >= 4 GiB or not 4 KiB aligned. */
int liuqin_ar_dsp_address(uint64_t phys_addr, uint32_t smmu_sid, uint64_t *out_dsp_addr);

/* =========================================================================
 * 2. SPF Graph Bring-Up Sequence Builder & State Machine
 * ========================================================================= */

typedef enum {
    LIUQIN_SPF_ROLE_PLAYBACK_QUAD_TDM = 1u, /* 48 kHz 16/24-bit 4-ch -> TERTIARY_TDM_RX_0 */
    LIUQIN_SPF_ROLE_CAPTURE_WCD9380   = 2u, /* 48 kHz 16/24-bit 1..4-ch <- TX_CODEC_DMA_TX_3 */
} LiuqinSpfRole;

typedef enum {
    LIUQIN_SPF_IDLE     = 0u,
    LIUQIN_SPF_OPENED   = 1u,
    LIUQIN_SPF_PREPARED = 2u,
    LIUQIN_SPF_RUNNING  = 3u,
    LIUQIN_SPF_STOPPED  = 4u,
    LIUQIN_SPF_CLOSED   = 5u,
    LIUQIN_SPF_FAULT    = 6u,
} LiuqinSpfState;

typedef struct {
    uint32_t sample_rate_hz; /* 48000 Hz */
    uint16_t bit_width;      /* 16 or 24 */
    uint16_t channels;       /* 4 for quad speaker playback, 1..4 for WCD9380 capture */
    uint32_t channel_mask;   /* 0x0f for playback slots 0..3; 0x01 default for WCD9380 AMIC1 */
} LiuqinAudioFormat;

typedef struct {
    LiuqinSpfRole role;
    LiuqinSpfState state;
    LiuqinAudioFormat format;
    uint32_t client_port;
    uint32_t subgraph_id;
    uint32_t container_id;
    uint32_t shmem_iid;
    uint32_t hw_ep_iid;
    uint32_t next_token;
    uint32_t pending_token;
    uint32_t pending_opcode;
    uint32_t mem_handle;
    uint64_t mapped_dsp_addr;
    uint32_t mapped_bytes;
    uint32_t last_dsp_status;
    bool awaiting_reply;
    bool configured;
} LiuqinSpfStream;

/* Standalone APM/PRM command builders (return packet size > 0, or negative error). */
int32_t liuqin_spf_build_get_state(uint8_t *out, size_t cap, uint32_t client_port, uint32_t token);
int32_t liuqin_spf_build_prm_clock(
    uint8_t *out,
    size_t cap,
    uint32_t client_port,
    uint32_t token,
    uint32_t clock_id,
    uint32_t rate_hz
);
int32_t liuqin_spf_build_prm_vote(
    uint8_t *out,
    size_t cap,
    uint32_t client_port,
    uint32_t token,
    uint32_t hw_core_id,
    bool enable
);

/* Stream lifecycle API. Each build_* returns encoded GPR packet size (>0) or negative error. */
int liuqin_spf_stream_init(
    LiuqinSpfStream *s,
    LiuqinSpfRole role,
    uint32_t client_port,
    const LiuqinAudioFormat *fmt
);
int liuqin_spf_stream_reset(LiuqinSpfStream *s);

int32_t liuqin_spf_build_open(LiuqinSpfStream *s, uint8_t *out, size_t cap);
int32_t liuqin_spf_build_configure(LiuqinSpfStream *s, uint8_t *out, size_t cap);
int32_t liuqin_spf_build_mem_map(
    LiuqinSpfStream *s,
    uint64_t phys_addr,
    uint32_t bytes,
    uint8_t *out,
    size_t cap
);
int32_t liuqin_spf_build_mem_unmap(LiuqinSpfStream *s, uint8_t *out, size_t cap);
int32_t liuqin_spf_build_prepare(LiuqinSpfStream *s, uint8_t *out, size_t cap);
int32_t liuqin_spf_build_start(LiuqinSpfStream *s, uint8_t *out, size_t cap);
int32_t liuqin_spf_build_stop(LiuqinSpfStream *s, uint8_t *out, size_t cap);
int32_t liuqin_spf_build_close(LiuqinSpfStream *s, uint8_t *out, size_t cap);
int32_t liuqin_spf_build_data_write(
    LiuqinSpfStream *s,
    uint32_t offset_bytes,
    uint32_t data_bytes,
    uint8_t *out,
    size_t cap
);
int32_t liuqin_spf_build_data_read(
    LiuqinSpfStream *s,
    uint32_t offset_bytes,
    uint32_t data_bytes,
    uint8_t *out,
    size_t cap
);

/* Processes an incoming GPR packet for stream s:
 *   > 0: matched pending command and transitioned cleanly
 *     0: packet ignored (unrelated port/token/domain)
 *   < 0: malformed packet or DSP error status (stream enters LIUQIN_SPF_FAULT) */
int liuqin_spf_handle_response(LiuqinSpfStream *s, const uint8_t *in, size_t len);

/* =========================================================================
 * 3. 19.2 MHz QTimer Real-Time Audio Ring-Buffer Pacing & Watermarks
 * ========================================================================= */

#define LIUQIN_AUDIO_DEFAULT_RATE_HZ        48000u
#define LIUQIN_AUDIO_PERIOD_5MS_FRAMES      240u  /* 5 ms @ 48 kHz = 96,000 QTimer ticks exact */
#define LIUQIN_AUDIO_PERIOD_10MS_FRAMES     480u  /* 10 ms @ 48 kHz = 192,000 QTimer ticks exact */
#define LIUQIN_AUDIO_RING_FRAMES            7680u /* 160 ms @ 48 kHz = 3,072,000 QTimer ticks exact */
#define LIUQIN_AUDIO_SAFETY_FRAMES          480u  /* 10 ms IOAudio2 safety offset */

typedef enum {
    LIUQIN_RT_OK        = 0u,
    LIUQIN_RT_UNDERRUN  = (1u << 0),
    LIUQIN_RT_OVERRUN   = (1u << 1),
    LIUQIN_RT_LATE_WAKE = (1u << 2),
    LIUQIN_RT_WRAPPED   = (1u << 3),
} LiuqinRtHealthFlags;

typedef struct {
    uint64_t qtimer_hz;            /* 19,200,000 Hz on SM8475 */
    uint32_t sample_rate_hz;       /* 48,000 Hz */
    uint32_t ring_frames;          /* e.g. 7680 */
    uint32_t period_frames;        /* e.g. 240 (5 ms) or 480 (10 ms) */
    uint32_t low_watermark_frames; /* Underrun warning threshold */
    uint32_t high_watermark_frames;/* Overrun warning threshold */
    uint64_t anchor_ticks;         /* QTimer tick at stream start (period 0) */
    uint64_t zero_anchor_ticks;    /* Published IOAudio2 zero-timestamp host tick */
    uint64_t zero_anchor_frames;   /* Published IOAudio2 zero-timestamp sample frame */
    uint64_t period_index;         /* Completed period counter */
    uint64_t consumer_frames;      /* Total frames consumed/paced */
    uint64_t wrap_count;           /* Ring wrap counter */
    uint64_t underrun_count;
    uint64_t overrun_count;
    uint64_t late_wake_count;
    int64_t last_error_ticks;      /* Signed wake offset (now - deadline) */
    uint64_t max_jitter_ticks;     /* Peak |now - deadline| observed */
    int64_t wrap_min_error_ticks;
    bool wrap_has_sample;
    uint64_t max_wrap_step_ticks;  /* Bounded phase slew per wrap */
} LiuqinRtAudioPacer;

/* Overflow-free, exact integer frame <-> QTimer tick conversions (zero float, zero drift). */
uint64_t liuqin_qtimer_frames_to_ticks(uint64_t frames, uint32_t sample_rate_hz, uint64_t qtimer_hz);
uint64_t liuqin_qtimer_ticks_to_frames(uint64_t ticks, uint32_t sample_rate_hz, uint64_t qtimer_hz);

/* Initializes the RT pacer anchored at start_ticks. Returns 0 on success, -1 on invalid geometry. */
int liuqin_rt_pacer_init(
    LiuqinRtAudioPacer *p,
    uint64_t start_ticks,
    uint64_t qtimer_hz,
    uint32_t sample_rate_hz,
    uint32_t ring_frames,
    uint32_t period_frames,
    uint32_t low_watermark_frames,
    uint32_t high_watermark_frames
);

/* Computes exact absolute QTimer deadline for period_idx from the stream anchor (zero cumulative drift). */
uint64_t liuqin_rt_pacer_deadline_for_period(const LiuqinRtAudioPacer *p, uint64_t period_idx);

/* Returns exact QTimer deadline for the next period (period_index + 1). */
uint64_t liuqin_rt_pacer_next_deadline(const LiuqinRtAudioPacer *p);

/* Evaluates ring-buffer occupancy and watermark status without mutating state. */
uint32_t liuqin_rt_pacer_check_watermarks(
    const LiuqinRtAudioPacer *p,
    uint64_t producer_frames,
    uint32_t *out_buffered_frames
);

/* Advances the pacer by one period at QTimer timestamp now_ticks with current HAL producer_frames.
 * Returns bitmask of LiuqinRtHealthFlags (0 = healthy, no drift/underrun/overrun/late wake). */
uint32_t liuqin_rt_pacer_step(
    LiuqinRtAudioPacer *p,
    uint64_t now_ticks,
    uint64_t producer_frames
);

#ifdef __cplusplus
}
#endif

#endif /* LIUQIN_AUDIO_REACH_H */
