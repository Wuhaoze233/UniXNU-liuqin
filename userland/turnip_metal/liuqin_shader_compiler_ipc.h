/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Xiaomi Pad 6 Pro (liuqin, Qualcomm SM8475 / Adreno 730.1, gpu_id 0x07030001)
 * Phase 3 TurnipMetal Out-of-Process Shader Compiler IPC Wire Protocol
 * (Metal AIR -> NIR -> Adreno 730 IR3).
 *
 * Design aligned with yzddmr6/onepluspad-2pro-macos TurnipMetal architecture:
 *   - Isolates LLVM / Mesa NIR / IR3 compilation in a dedicated helper process
 *     to prevent LLVM symbol collisions and compiler crashes inside WindowServer
 *     and Metal applications.
 *   - Deterministic FIPS 180-4 SHA-256 pipeline cache key covering Metal AIR
 *     bitcode hash, entry point name, target GPU ID (0x07030001), NIR/IR3 ABI
 *     revision, UBWC 4.0 / MSAA / GMEM tile state, compiler flags, and
 *     order-independent canonicalized specialization constants.
 *   - Strictly versioned, CRC32-authenticated, length-bounded little-endian wire
 *     framing with zero dynamic allocation and zero floating-point arithmetic.
 *
 * Pure ISO C11 / C++17 header-only implementation.
 */

#ifndef LIUQIN_SHADER_COMPILER_IPC_H
#define LIUQIN_SHADER_COMPILER_IPC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------
 * Protocol identity, target hardware defaults, and hard security bounds
 * ------------------------------------------------------------------------- */

#define LIUQIN_SC_IPC_MAGIC             0x4353514Cu /* 'L','Q','S','C' little-endian */
#define LIUQIN_SC_IPC_VERSION_MAJOR     1u
#define LIUQIN_SC_IPC_VERSION_MINOR     0u
#define LIUQIN_SC_IPC_VERSION           ((LIUQIN_SC_IPC_VERSION_MAJOR << 16u) | LIUQIN_SC_IPC_VERSION_MINOR)
#define LIUQIN_SC_IPC_HDR_BYTES         32u

#define LIUQIN_SC_GPU_ID_ADRENO730      0x07030001u
#define LIUQIN_SC_IR3_ISA_GEN_A7XX      7u
#define LIUQIN_SC_UBWC_VERSION_NONE     0u
#define LIUQIN_SC_UBWC_VERSION_4_0      4u
#define LIUQIN_SC_A730_MAX_FULL_REGS    48u
#define LIUQIN_SC_A730_MAX_HALF_REGS    48u
#define LIUQIN_SC_A730_MAX_SHARED_MEM   32768u /* 32 KiB per workgroup local memory */
#define LIUQIN_SC_IR3_INSN_BYTES        8u     /* 64-bit Adreno IR3 instructions */

/* Hard wire limits (prevent OOM / DoS on untrusted IPC frames) */
#define LIUQIN_SC_IPC_MAX_ENTRY_NAME    128u
#define LIUQIN_SC_IPC_MAX_SPEC_CONSTS   64u
#define LIUQIN_SC_IPC_MAX_AIR_BYTES     (4u * 1024u * 1024u) /* 4 MiB max AIR bitcode */
#define LIUQIN_SC_IPC_MAX_IR3_BYTES     (2u * 1024u * 1024u) /* 2 MiB max IR3 binary */
#define LIUQIN_SC_IPC_MAX_DIAG_BYTES    4096u
#define LIUQIN_SC_IPC_MAX_FRAME_BYTES   (6u * 1024u * 1024u) /* 6 MiB hard frame cap */
#define LIUQIN_SC_IPC_MAX_PAYLOAD_BYTES (LIUQIN_SC_IPC_MAX_FRAME_BYTES - LIUQIN_SC_IPC_HDR_BYTES)

#define LIUQIN_SC_HELLO_REQ_BODY_BYTES  16u
#define LIUQIN_SC_HELLO_RSP_BODY_BYTES  24u
#define LIUQIN_SC_COMPILE_REQ_BODY_BYTES 32u
#define LIUQIN_SC_COMPILE_RSP_BODY_BYTES 80u
#define LIUQIN_SC_CACHE_QRY_BODY_BYTES  40u
#define LIUQIN_SC_SPEC_CONST_WIRE_BYTES 16u

/* Frame flags */
#define LIUQIN_SC_FRAME_FLAG_NONE       0u
#define LIUQIN_SC_FRAME_FLAG_CACHE_ONLY (1u << 0)
#define LIUQIN_SC_FRAME_FLAG_PRIORITY   (1u << 1)
#define LIUQIN_SC_FRAME_FLAG_KNOWN_MASK 0x03u

/* Compiler pipeline flags */
#define LIUQIN_SC_CFLAG_NONE            0u
#define LIUQIN_SC_CFLAG_DEBUG_INFO      (1u << 0)
#define LIUQIN_SC_CFLAG_ROBUST_ACCESS   (1u << 1)
#define LIUQIN_SC_CFLAG_LOWER_Y_FLIP    (1u << 2)
#define LIUQIN_SC_CFLAG_HALF_ALU_OPT    (1u << 3)
#define LIUQIN_SC_CFLAG_KNOWN_MASK      0x0Fu

/* Capability bits advertised in HELLO */
#define LIUQIN_SC_CAP_AIR_TO_NIR        (1u << 0)
#define LIUQIN_SC_CAP_NIR_TO_IR3_A730   (1u << 1)
#define LIUQIN_SC_CAP_DISK_CACHE        (1u << 2)
#define LIUQIN_SC_CAP_TILE_SHADERS      (1u << 3)
#define LIUQIN_SC_CAP_UBWC4_OPT         (1u << 4)

/* -------------------------------------------------------------------------
 * Enumerations & protocol structs
 * ------------------------------------------------------------------------- */

typedef enum LiuqinScStatus {
    LIUQIN_SC_OK                  = 0,
    LIUQIN_SC_ERR_INVALID_ARG     = -1,
    LIUQIN_SC_ERR_TOO_SMALL       = -2,
    LIUQIN_SC_ERR_BAD_MAGIC       = -3,
    LIUQIN_SC_ERR_BAD_VERSION     = -4,
    LIUQIN_SC_ERR_BAD_MSG_TYPE    = -5,
    LIUQIN_SC_ERR_BAD_CRC         = -6,
    LIUQIN_SC_ERR_BOUNDS          = -7,
    LIUQIN_SC_ERR_TRAILING_BYTES  = -8,
    LIUQIN_SC_ERR_BAD_STATE       = -9,
    LIUQIN_SC_ERR_BAD_ENTRY_NAME  = -10,
    LIUQIN_SC_ERR_BAD_SPEC_CONST  = -11,
    LIUQIN_SC_ERR_DUP_SPEC_CONST  = -12,
    LIUQIN_SC_ERR_BAD_IR3_ALIGN   = -13,
    LIUQIN_SC_ERR_COMPILE_FAILED  = -14,
    LIUQIN_SC_STATUS_CACHE_MISS   = -15
} LiuqinScStatus;

typedef enum LiuqinScMsgType {
    LIUQIN_SC_MSG_HELLO_REQ       = 1u,
    LIUQIN_SC_MSG_HELLO_RSP       = 2u,
    LIUQIN_SC_MSG_COMPILE_REQ     = 3u,
    LIUQIN_SC_MSG_COMPILE_RSP     = 4u,
    LIUQIN_SC_MSG_CACHE_QUERY_REQ = 5u,
    LIUQIN_SC_MSG_CACHE_QUERY_RSP = 6u,
    LIUQIN_SC_MSG_PING            = 7u,
    LIUQIN_SC_MSG_PONG            = 8u
} LiuqinScMsgType;

typedef enum LiuqinScStage {
    LIUQIN_SC_STAGE_VERTEX   = 1u,
    LIUQIN_SC_STAGE_FRAGMENT = 2u,
    LIUQIN_SC_STAGE_COMPUTE  = 3u,
    LIUQIN_SC_STAGE_TILE     = 4u
} LiuqinScStage;

typedef enum LiuqinScSpecType {
    LIUQIN_SC_SPEC_BOOL    = 1u,
    LIUQIN_SC_SPEC_INT32   = 2u,
    LIUQIN_SC_SPEC_UINT32  = 3u,
    LIUQIN_SC_SPEC_FLOAT32 = 4u, /* Carried as exact IEEE-754 raw bits */
    LIUQIN_SC_SPEC_UINT64  = 5u
} LiuqinScSpecType;

typedef struct LiuqinScFrameHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t msg_type;
    uint32_t flags;
    uint64_t request_id;
    uint32_t payload_bytes;
    uint32_t frame_crc32;
} LiuqinScFrameHeader;

typedef struct LiuqinScSpecConst {
    uint32_t index;
    uint32_t type_tag;  /* LiuqinScSpecType */
    uint64_t raw_value; /* Raw bit representation (no float math) */
} LiuqinScSpecConst;

typedef struct LiuqinScPipelineState {
    uint32_t gpu_id;          /* 0x07030001 for Adreno 730.1 */
    uint32_t nir_ir3_abi_rev; /* Compiler IR/pass revision for cache invalidation */
    uint32_t compiler_flags;  /* LIUQIN_SC_CFLAG_* */
    uint8_t  stage;           /* LiuqinScStage */
    uint8_t  ubwc_version;    /* 0 (disabled) or 4 (UBWC 4.0) */
    uint8_t  ubwc_enabled;    /* 0 or 1 */
    uint8_t  msaa_samples;    /* 1, 2, or 4 */
    uint8_t  sample_shading;  /* 0 or 1 */
    uint8_t  gmem_tile_mode;  /* 0 (sysmem) or 1 (GMEM 2 MiB binned) */
    uint8_t  color_rt_mask;   /* Bits [3:0] active MRTs 0..3 */
    uint8_t  fast_math;       /* 0 or 1 */
} LiuqinScPipelineState;

typedef struct LiuqinScHelloReq {
    uint64_t request_id;
    uint32_t flags;
    uint32_t client_abi;
    uint32_t expected_gpu_id;
    uint32_t client_pid;
    uint32_t requested_caps;
} LiuqinScHelloReq;

typedef struct LiuqinScHelloRsp {
    uint64_t request_id;
    uint32_t flags;
    int32_t  status;
    uint32_t gpu_id;
    uint32_t ir3_isa_gen;
    uint32_t nir_ir3_abi_rev;
    uint32_t server_caps;
    uint32_t max_air_bytes;
} LiuqinScHelloRsp;

typedef struct LiuqinScCompileReq {
    uint64_t              request_id;
    uint32_t              flags;
    LiuqinScPipelineState state;
    const char           *entry_name; /* Non-NUL-terminated view when decoded */
    uint32_t              entry_len;
    uint32_t              spec_count;
    LiuqinScSpecConst     spec_consts[LIUQIN_SC_IPC_MAX_SPEC_CONSTS];
    const uint8_t        *air_data;
    uint32_t              air_bytes;
} LiuqinScCompileReq;

typedef struct LiuqinScCompileRsp {
    uint64_t       request_id;
    uint32_t       flags;
    uint32_t       msg_type;       /* COMPILE_RSP or CACHE_QUERY_RSP */
    int32_t        compile_status; /* LIUQIN_SC_OK, ERR_COMPILE_FAILED, STATUS_CACHE_MISS */
    uint32_t       gpu_id;
    uint8_t        cache_key[32];
    const uint8_t *ir3_binary;
    uint32_t       ir3_bytes;
    const char    *diag_text;
    uint32_t       diag_bytes;
    uint32_t       full_regs;
    uint32_t       half_regs;
    uint32_t       const_len_vec4;
    uint32_t       shared_mem_bytes;
    uint32_t       branchstack;
    bool           cache_hit;
    uint64_t       compile_time_us;
} LiuqinScCompileRsp;

typedef struct LiuqinScCacheQueryReq {
    uint64_t request_id;
    uint32_t flags;
    uint32_t gpu_id;
    uint32_t nir_ir3_abi_rev;
    uint8_t  cache_key[32];
} LiuqinScCacheQueryReq;

/* -------------------------------------------------------------------------
 * Freestanding byte & little-endian helpers (no <string.h> dependency)
 * ------------------------------------------------------------------------- */

static inline void lq_sc_memzero(void *dst, size_t len)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0u; i < len; ++i) {
        p[i] = 0u;
    }
}

static inline void lq_sc_memcpy(void *dst, const void *src, size_t len)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0u; i < len; ++i) {
        d[i] = s[i];
    }
}

static inline void lq_sc_wr32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8u) & 0xFFu);
    p[2] = (uint8_t)((v >> 16u) & 0xFFu);
    p[3] = (uint8_t)((v >> 24u) & 0xFFu);
}

static inline void lq_sc_wr64_le(uint8_t *p, uint64_t v)
{
    lq_sc_wr32_le(p, (uint32_t)(v & 0xFFFFFFFFULL));
    lq_sc_wr32_le(p + 4u, (uint32_t)((v >> 32u) & 0xFFFFFFFFULL));
}

static inline uint32_t lq_sc_rd32_le(const uint8_t *p)
{
    return ((uint32_t)p[0])
         | ((uint32_t)p[1] << 8u)
         | ((uint32_t)p[2] << 16u)
         | ((uint32_t)p[3] << 24u);
}

static inline uint64_t lq_sc_rd64_le(const uint8_t *p)
{
    return (uint64_t)lq_sc_rd32_le(p)
         | ((uint64_t)lq_sc_rd32_le(p + 4u) << 32u);
}

/* -------------------------------------------------------------------------
 * IEEE 802.3 CRC-32 (polynomial 0xEDB88320, streaming update)
 * ------------------------------------------------------------------------- */

static inline uint32_t lq_sc_crc32_update(uint32_t crc, const uint8_t *data, size_t len)
{
    crc = ~crc;
    for (size_t i = 0u; i < len; ++i) {
        crc ^= (uint32_t)data[i];
        for (uint32_t b = 0u; b < 8u; ++b) {
            const uint32_t mask = (uint32_t)(-(int32_t)(crc & 1u));
            crc = (crc >> 1u) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

/* -------------------------------------------------------------------------
 * Self-contained FIPS 180-4 SHA-256 (zero allocation, streaming API)
 * ------------------------------------------------------------------------- */

typedef struct LiuqinScSha256Ctx {
    uint32_t h[8];
    uint64_t total_bytes;
    uint8_t  block[64];
    size_t   block_len;
} LiuqinScSha256Ctx;

static inline uint32_t lq_sc_rotr32(uint32_t x, uint32_t n)
{
    return (x >> n) | (x << (32u - n));
}

static inline void lq_sc_sha256_compress(LiuqinScSha256Ctx *ctx, const uint8_t blk[64])
{
    static const uint32_t k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
        0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
        0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
        0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
        0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
        0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
        0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
        0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    };

    uint32_t w[64];
    for (uint32_t i = 0u; i < 16u; ++i) {
        w[i] = ((uint32_t)blk[4u * i] << 24u)
             | ((uint32_t)blk[4u * i + 1u] << 16u)
             | ((uint32_t)blk[4u * i + 2u] << 8u)
             | ((uint32_t)blk[4u * i + 3u]);
    }
    for (uint32_t i = 16u; i < 64u; ++i) {
        const uint32_t s0 = lq_sc_rotr32(w[i - 15u], 7u)
                          ^ lq_sc_rotr32(w[i - 15u], 18u)
                          ^ (w[i - 15u] >> 3u);
        const uint32_t s1 = lq_sc_rotr32(w[i - 2u], 17u)
                          ^ lq_sc_rotr32(w[i - 2u], 19u)
                          ^ (w[i - 2u] >> 10u);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }

    uint32_t a = ctx->h[0];
    uint32_t b = ctx->h[1];
    uint32_t c = ctx->h[2];
    uint32_t d = ctx->h[3];
    uint32_t e = ctx->h[4];
    uint32_t f = ctx->h[5];
    uint32_t g = ctx->h[6];
    uint32_t h = ctx->h[7];

    for (uint32_t i = 0u; i < 64u; ++i) {
        const uint32_t S1    = lq_sc_rotr32(e, 6u) ^ lq_sc_rotr32(e, 11u) ^ lq_sc_rotr32(e, 25u);
        const uint32_t ch    = (e & f) ^ ((~e) & g);
        const uint32_t temp1 = h + S1 + ch + k[i] + w[i];
        const uint32_t S0    = lq_sc_rotr32(a, 2u) ^ lq_sc_rotr32(a, 13u) ^ lq_sc_rotr32(a, 22u);
        const uint32_t maj   = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t temp2 = S0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    ctx->h[0] += a;
    ctx->h[1] += b;
    ctx->h[2] += c;
    ctx->h[3] += d;
    ctx->h[4] += e;
    ctx->h[5] += f;
    ctx->h[6] += g;
    ctx->h[7] += h;
}

static inline void liuqin_sc_sha256_init(LiuqinScSha256Ctx *ctx)
{
    ctx->h[0] = 0x6a09e667u;
    ctx->h[1] = 0xbb67ae85u;
    ctx->h[2] = 0x3c6ef372u;
    ctx->h[3] = 0xa54ff53au;
    ctx->h[4] = 0x510e527fu;
    ctx->h[5] = 0x9b05688cu;
    ctx->h[6] = 0x1f83d9abu;
    ctx->h[7] = 0x5be0cd19u;
    ctx->total_bytes = 0ULL;
    ctx->block_len   = 0u;
    lq_sc_memzero(ctx->block, sizeof(ctx->block));
}

static inline void liuqin_sc_sha256_update(LiuqinScSha256Ctx *ctx,
                                           const uint8_t *data,
                                           size_t len)
{
    ctx->total_bytes += (uint64_t)len;
    size_t off = 0u;

    if (ctx->block_len > 0u) {
        const size_t take = (len < (64u - ctx->block_len)) ? len : (64u - ctx->block_len);
        lq_sc_memcpy(ctx->block + ctx->block_len, data, take);
        ctx->block_len += take;
        off += take;
        if (ctx->block_len == 64u) {
            lq_sc_sha256_compress(ctx, ctx->block);
            ctx->block_len = 0u;
        }
    }

    while (off + 64u <= len) {
        lq_sc_sha256_compress(ctx, data + off);
        off += 64u;
    }

    if (off < len) {
        const size_t rem = len - off;
        lq_sc_memcpy(ctx->block, data + off, rem);
        ctx->block_len = rem;
    }
}

static inline void liuqin_sc_sha256_final(LiuqinScSha256Ctx *ctx, uint8_t out_digest[32])
{
    const uint64_t total_bits = ctx->total_bytes * 8ULL;

    ctx->block[ctx->block_len++] = 0x80u;
    if (ctx->block_len > 56u) {
        while (ctx->block_len < 64u) {
            ctx->block[ctx->block_len++] = 0u;
        }
        lq_sc_sha256_compress(ctx, ctx->block);
        ctx->block_len = 0u;
    }
    while (ctx->block_len < 56u) {
        ctx->block[ctx->block_len++] = 0u;
    }

    for (uint32_t i = 0u; i < 8u; ++i) {
        ctx->block[56u + i] = (uint8_t)((total_bits >> (56u - 8u * i)) & 0xFFULL);
    }
    lq_sc_sha256_compress(ctx, ctx->block);

    for (uint32_t i = 0u; i < 8u; ++i) {
        out_digest[4u * i]      = (uint8_t)((ctx->h[i] >> 24u) & 0xFFu);
        out_digest[4u * i + 1u] = (uint8_t)((ctx->h[i] >> 16u) & 0xFFu);
        out_digest[4u * i + 2u] = (uint8_t)((ctx->h[i] >> 8u) & 0xFFu);
        out_digest[4u * i + 3u] = (uint8_t)(ctx->h[i] & 0xFFu);
    }
}

static inline void liuqin_sc_sha256(const uint8_t *data, size_t len, uint8_t out_digest[32])
{
    LiuqinScSha256Ctx ctx;
    liuqin_sc_sha256_init(&ctx);
    if (data && len > 0u) {
        liuqin_sc_sha256_update(&ctx, data, len);
    }
    liuqin_sc_sha256_final(&ctx, out_digest);
}

/* -------------------------------------------------------------------------
 * Validation helpers for pipeline state, entry names, and spec constants
 * ------------------------------------------------------------------------- */

static inline LiuqinScStatus liuqin_sc_validate_pipeline_state(const LiuqinScPipelineState *st)
{
    if (!st) {
        return LIUQIN_SC_ERR_INVALID_ARG;
    }
    if (st->gpu_id == 0u) {
        return LIUQIN_SC_ERR_BAD_STATE;
    }
    if (st->stage < LIUQIN_SC_STAGE_VERTEX || st->stage > LIUQIN_SC_STAGE_TILE) {
        return LIUQIN_SC_ERR_BAD_STATE;
    }
    if (st->ubwc_enabled > 1u || st->sample_shading > 1u ||
        st->gmem_tile_mode > 1u || st->fast_math > 1u) {
        return LIUQIN_SC_ERR_BAD_STATE;
    }
    if (st->ubwc_enabled == 1u && st->ubwc_version != LIUQIN_SC_UBWC_VERSION_4_0) {
        return LIUQIN_SC_ERR_BAD_STATE;
    }
    if (st->ubwc_enabled == 0u &&
        st->ubwc_version != LIUQIN_SC_UBWC_VERSION_NONE &&
        st->ubwc_version != LIUQIN_SC_UBWC_VERSION_4_0) {
        return LIUQIN_SC_ERR_BAD_STATE;
    }
    if (st->msaa_samples != 1u && st->msaa_samples != 2u && st->msaa_samples != 4u) {
        return LIUQIN_SC_ERR_BAD_STATE;
    }
    if ((st->color_rt_mask & ~0x0Fu) != 0u) {
        return LIUQIN_SC_ERR_BAD_STATE;
    }
    if ((st->compiler_flags & ~LIUQIN_SC_CFLAG_KNOWN_MASK) != 0u) {
        return LIUQIN_SC_ERR_BAD_STATE;
    }
    return LIUQIN_SC_OK;
}

static inline LiuqinScStatus liuqin_sc_validate_entry_name(const char *name, uint32_t len)
{
    if (!name || len == 0u || len > LIUQIN_SC_IPC_MAX_ENTRY_NAME) {
        return LIUQIN_SC_ERR_BAD_ENTRY_NAME;
    }
    for (uint32_t i = 0u; i < len; ++i) {
        const uint8_t ch = (uint8_t)name[i];
        /* Reject NUL and ASCII control characters */
        if (ch < 0x20u || ch == 0x7Fu) {
            return LIUQIN_SC_ERR_BAD_ENTRY_NAME;
        }
    }
    return LIUQIN_SC_OK;
}

static inline LiuqinScStatus liuqin_sc_validate_and_sort_specs(
    const LiuqinScSpecConst *specs,
    uint32_t spec_count,
    LiuqinScSpecConst out_sorted[LIUQIN_SC_IPC_MAX_SPEC_CONSTS])
{
    if (spec_count > LIUQIN_SC_IPC_MAX_SPEC_CONSTS) {
        return LIUQIN_SC_ERR_BOUNDS;
    }
    if (spec_count > 0u && !specs) {
        return LIUQIN_SC_ERR_INVALID_ARG;
    }

    for (uint32_t i = 0u; i < spec_count; ++i) {
        if (specs[i].type_tag < LIUQIN_SC_SPEC_BOOL ||
            specs[i].type_tag > LIUQIN_SC_SPEC_UINT64) {
            return LIUQIN_SC_ERR_BAD_SPEC_CONST;
        }
        if (specs[i].type_tag == LIUQIN_SC_SPEC_BOOL && specs[i].raw_value > 1ULL) {
            return LIUQIN_SC_ERR_BAD_SPEC_CONST;
        }
        out_sorted[i] = specs[i];
    }

    /* Insertion sort by specialization constant index ascending (N <= 64) */
    for (uint32_t i = 1u; i < spec_count; ++i) {
        const LiuqinScSpecConst key = out_sorted[i];
        uint32_t j = i;
        while (j > 0u && out_sorted[j - 1u].index > key.index) {
            out_sorted[j] = out_sorted[j - 1u];
            --j;
        }
        out_sorted[j] = key;
    }

    /* Reject duplicate function constant indices */
    for (uint32_t i = 1u; i < spec_count; ++i) {
        if (out_sorted[i].index == out_sorted[i - 1u].index) {
            return LIUQIN_SC_ERR_DUP_SPEC_CONST;
        }
    }
    return LIUQIN_SC_OK;
}

/* -------------------------------------------------------------------------
 * Deterministic SHA-256 pipeline cache key builder
 * ------------------------------------------------------------------------- */

static inline LiuqinScStatus liuqin_sc_compute_cache_key_from_air_hash(
    const uint8_t air_sha256[32],
    const char *entry_name,
    uint32_t entry_len,
    const LiuqinScPipelineState *state,
    const LiuqinScSpecConst *specs,
    uint32_t spec_count,
    uint8_t out_key[32])
{
    if (!air_sha256 || !state || !out_key) {
        return LIUQIN_SC_ERR_INVALID_ARG;
    }

    LiuqinScStatus st = liuqin_sc_validate_pipeline_state(state);
    if (st != LIUQIN_SC_OK) {
        return st;
    }
    st = liuqin_sc_validate_entry_name(entry_name, entry_len);
    if (st != LIUQIN_SC_OK) {
        return st;
    }

    LiuqinScSpecConst sorted[LIUQIN_SC_IPC_MAX_SPEC_CONSTS];
    st = liuqin_sc_validate_and_sort_specs(specs, spec_count, sorted);
    if (st != LIUQIN_SC_OK) {
        return st;
    }

    static const uint8_t kDomainTag[33] = "LIUQIN-TURNIP-METAL-IR3-CACHE-V1";
    LiuqinScSha256Ctx h;
    liuqin_sc_sha256_init(&h);
    liuqin_sc_sha256_update(&h, kDomainTag, sizeof(kDomainTag));
    liuqin_sc_sha256_update(&h, air_sha256, 32u);

    uint8_t u32buf[4];
    lq_sc_wr32_le(u32buf, entry_len);
    liuqin_sc_sha256_update(&h, u32buf, 4u);
    liuqin_sc_sha256_update(&h, (const uint8_t *)entry_name, entry_len);

    uint8_t state_wire[20];
    lq_sc_wr32_le(state_wire + 0u,  state->gpu_id);
    lq_sc_wr32_le(state_wire + 4u,  state->nir_ir3_abi_rev);
    lq_sc_wr32_le(state_wire + 8u,  state->compiler_flags);
    state_wire[12] = state->stage;
    state_wire[13] = state->ubwc_version;
    state_wire[14] = state->ubwc_enabled;
    state_wire[15] = state->msaa_samples;
    state_wire[16] = state->sample_shading;
    state_wire[17] = state->gmem_tile_mode;
    state_wire[18] = state->color_rt_mask;
    state_wire[19] = state->fast_math;
    liuqin_sc_sha256_update(&h, state_wire, sizeof(state_wire));

    lq_sc_wr32_le(u32buf, spec_count);
    liuqin_sc_sha256_update(&h, u32buf, 4u);

    for (uint32_t i = 0u; i < spec_count; ++i) {
        uint8_t sb[LIUQIN_SC_SPEC_CONST_WIRE_BYTES];
        lq_sc_wr32_le(sb + 0u, sorted[i].index);
        lq_sc_wr32_le(sb + 4u, sorted[i].type_tag);
        lq_sc_wr64_le(sb + 8u, sorted[i].raw_value);
        liuqin_sc_sha256_update(&h, sb, sizeof(sb));
    }

    liuqin_sc_sha256_final(&h, out_key);
    return LIUQIN_SC_OK;
}

static inline LiuqinScStatus liuqin_sc_compute_cache_key(
    const uint8_t *air_data,
    uint32_t air_bytes,
    const char *entry_name,
    uint32_t entry_len,
    const LiuqinScPipelineState *state,
    const LiuqinScSpecConst *specs,
    uint32_t spec_count,
    uint8_t out_key[32])
{
    if (!air_data || air_bytes == 0u || air_bytes > LIUQIN_SC_IPC_MAX_AIR_BYTES) {
        return LIUQIN_SC_ERR_BOUNDS;
    }
    uint8_t air_sha[32];
    liuqin_sc_sha256(air_data, air_bytes, air_sha);
    return liuqin_sc_compute_cache_key_from_air_hash(
        air_sha, entry_name, entry_len, state, specs, spec_count, out_key);
}

/* -------------------------------------------------------------------------
 * Common frame header encode / peek / verify
 * ------------------------------------------------------------------------- */

static inline LiuqinScStatus lq_sc_finalize_frame(uint8_t *buf,
                                                  uint32_t msg_type,
                                                  uint32_t flags,
                                                  uint64_t request_id,
                                                  uint32_t payload_bytes)
{
    if ((flags & ~LIUQIN_SC_FRAME_FLAG_KNOWN_MASK) != 0u) {
        return LIUQIN_SC_ERR_INVALID_ARG;
    }
    if (payload_bytes > LIUQIN_SC_IPC_MAX_PAYLOAD_BYTES) {
        return LIUQIN_SC_ERR_BOUNDS;
    }

    lq_sc_wr32_le(buf + 0u,  LIUQIN_SC_IPC_MAGIC);
    lq_sc_wr32_le(buf + 4u,  LIUQIN_SC_IPC_VERSION);
    lq_sc_wr32_le(buf + 8u,  msg_type);
    lq_sc_wr32_le(buf + 12u, flags);
    lq_sc_wr64_le(buf + 16u, request_id);
    lq_sc_wr32_le(buf + 24u, payload_bytes);

    uint32_t crc = lq_sc_crc32_update(0u, buf, 28u);
    if (payload_bytes > 0u) {
        crc = lq_sc_crc32_update(crc, buf + LIUQIN_SC_IPC_HDR_BYTES, payload_bytes);
    }
    lq_sc_wr32_le(buf + 28u, crc);
    return LIUQIN_SC_OK;
}

static inline LiuqinScStatus liuqin_sc_peek_frame_header(const uint8_t *buf,
                                                         size_t buf_len,
                                                         LiuqinScFrameHeader *out_hdr)
{
    if (!buf || !out_hdr) {
        return LIUQIN_SC_ERR_INVALID_ARG;
    }
    if (buf_len < LIUQIN_SC_IPC_HDR_BYTES) {
        return LIUQIN_SC_ERR_TOO_SMALL;
    }

    const uint32_t magic = lq_sc_rd32_le(buf + 0u);
    if (magic != LIUQIN_SC_IPC_MAGIC) {
        return LIUQIN_SC_ERR_BAD_MAGIC;
    }

    const uint32_t ver = lq_sc_rd32_le(buf + 4u);
    if ((ver >> 16u) != LIUQIN_SC_IPC_VERSION_MAJOR) {
        return LIUQIN_SC_ERR_BAD_VERSION;
    }

    const uint32_t msg_type = lq_sc_rd32_le(buf + 8u);
    if (msg_type < LIUQIN_SC_MSG_HELLO_REQ || msg_type > LIUQIN_SC_MSG_PONG) {
        return LIUQIN_SC_ERR_BAD_MSG_TYPE;
    }

    const uint32_t flags = lq_sc_rd32_le(buf + 12u);
    if ((flags & ~LIUQIN_SC_FRAME_FLAG_KNOWN_MASK) != 0u) {
        return LIUQIN_SC_ERR_INVALID_ARG;
    }

    const uint32_t payload_bytes = lq_sc_rd32_le(buf + 24u);
    if (payload_bytes > LIUQIN_SC_IPC_MAX_PAYLOAD_BYTES) {
        return LIUQIN_SC_ERR_BOUNDS;
    }

    out_hdr->magic         = magic;
    out_hdr->version       = ver;
    out_hdr->msg_type      = msg_type;
    out_hdr->flags         = flags;
    out_hdr->request_id    = lq_sc_rd64_le(buf + 16u);
    out_hdr->payload_bytes = payload_bytes;
    out_hdr->frame_crc32   = lq_sc_rd32_le(buf + 28u);
    return LIUQIN_SC_OK;
}

static inline LiuqinScStatus lq_sc_verify_frame(const uint8_t *buf,
                                                size_t buf_len,
                                                uint32_t expected_msg_type,
                                                LiuqinScFrameHeader *out_hdr)
{
    LiuqinScFrameHeader hdr;
    const LiuqinScStatus pst = liuqin_sc_peek_frame_header(buf, buf_len, &hdr);
    if (pst != LIUQIN_SC_OK) {
        return pst;
    }
    if (expected_msg_type != 0u && hdr.msg_type != expected_msg_type) {
        return LIUQIN_SC_ERR_BAD_MSG_TYPE;
    }
    const size_t expected_total = (size_t)LIUQIN_SC_IPC_HDR_BYTES + (size_t)hdr.payload_bytes;
    if (buf_len < expected_total) {
        return LIUQIN_SC_ERR_TOO_SMALL;
    }
    if (buf_len > expected_total) {
        return LIUQIN_SC_ERR_TRAILING_BYTES;
    }

    uint32_t calc = lq_sc_crc32_update(0u, buf, 28u);
    if (hdr.payload_bytes > 0u) {
        calc = lq_sc_crc32_update(calc, buf + LIUQIN_SC_IPC_HDR_BYTES, hdr.payload_bytes);
    }
    if (calc != hdr.frame_crc32) {
        return LIUQIN_SC_ERR_BAD_CRC;
    }

    *out_hdr = hdr;
    return LIUQIN_SC_OK;
}

/* -------------------------------------------------------------------------
 * HELLO_REQ / HELLO_RSP encode & decode
 * ------------------------------------------------------------------------- */

static inline LiuqinScStatus liuqin_sc_encode_hello_req(const LiuqinScHelloReq *req,
                                                        uint8_t *out_buf,
                                                        size_t out_cap,
                                                        size_t *out_len)
{
    if (!req || !out_buf || !out_len) {
        return LIUQIN_SC_ERR_INVALID_ARG;
    }
    if (req->expected_gpu_id == 0u) {
        return LIUQIN_SC_ERR_BAD_STATE;
    }
    const size_t total = (size_t)LIUQIN_SC_IPC_HDR_BYTES + (size_t)LIUQIN_SC_HELLO_REQ_BODY_BYTES;
    if (out_cap < total) {
        return LIUQIN_SC_ERR_TOO_SMALL;
    }

    uint8_t *p = out_buf + LIUQIN_SC_IPC_HDR_BYTES;
    lq_sc_wr32_le(p + 0u,  req->client_abi);
    lq_sc_wr32_le(p + 4u,  req->expected_gpu_id);
    lq_sc_wr32_le(p + 8u,  req->client_pid);
    lq_sc_wr32_le(p + 12u, req->requested_caps);

    const LiuqinScStatus st = lq_sc_finalize_frame(
        out_buf, LIUQIN_SC_MSG_HELLO_REQ, req->flags, req->request_id,
        LIUQIN_SC_HELLO_REQ_BODY_BYTES);
    if (st != LIUQIN_SC_OK) {
        return st;
    }
    *out_len = total;
    return LIUQIN_SC_OK;
}

static inline LiuqinScStatus liuqin_sc_decode_hello_req(const uint8_t *buf,
                                                        size_t buf_len,
                                                        LiuqinScHelloReq *out_req)
{
    if (!buf || !out_req) {
        return LIUQIN_SC_ERR_INVALID_ARG;
    }
    lq_sc_memzero(out_req, sizeof(*out_req));

    LiuqinScFrameHeader hdr;
    const LiuqinScStatus st = lq_sc_verify_frame(buf, buf_len, LIUQIN_SC_MSG_HELLO_REQ, &hdr);
    if (st != LIUQIN_SC_OK) {
        return st;
    }
    if (hdr.payload_bytes != LIUQIN_SC_HELLO_REQ_BODY_BYTES) {
        return LIUQIN_SC_ERR_BOUNDS;
    }

    const uint8_t *p = buf + LIUQIN_SC_IPC_HDR_BYTES;
    const uint32_t gpu_id = lq_sc_rd32_le(p + 4u);
    if (gpu_id == 0u) {
        return LIUQIN_SC_ERR_BAD_STATE;
    }

    out_req->request_id      = hdr.request_id;
    out_req->flags           = hdr.flags;
    out_req->client_abi      = lq_sc_rd32_le(p + 0u);
    out_req->expected_gpu_id = gpu_id;
    out_req->client_pid      = lq_sc_rd32_le(p + 8u);
    out_req->requested_caps  = lq_sc_rd32_le(p + 12u);
    return LIUQIN_SC_OK;
}

static inline LiuqinScStatus liuqin_sc_encode_hello_rsp(const LiuqinScHelloRsp *rsp,
                                                        uint8_t *out_buf,
                                                        size_t out_cap,
                                                        size_t *out_len)
{
    if (!rsp || !out_buf || !out_len) {
        return LIUQIN_SC_ERR_INVALID_ARG;
    }
    if (rsp->gpu_id == 0u || rsp->max_air_bytes > LIUQIN_SC_IPC_MAX_AIR_BYTES) {
        return LIUQIN_SC_ERR_BOUNDS;
    }
    const size_t total = (size_t)LIUQIN_SC_IPC_HDR_BYTES + (size_t)LIUQIN_SC_HELLO_RSP_BODY_BYTES;
    if (out_cap < total) {
        return LIUQIN_SC_ERR_TOO_SMALL;
    }

    uint8_t *p = out_buf + LIUQIN_SC_IPC_HDR_BYTES;
    lq_sc_wr32_le(p + 0u,  (uint32_t)rsp->status);
    lq_sc_wr32_le(p + 4u,  rsp->gpu_id);
    lq_sc_wr32_le(p + 8u,  rsp->ir3_isa_gen);
    lq_sc_wr32_le(p + 12u, rsp->nir_ir3_abi_rev);
    lq_sc_wr32_le(p + 16u, rsp->server_caps);
    lq_sc_wr32_le(p + 20u, rsp->max_air_bytes);

    const LiuqinScStatus st = lq_sc_finalize_frame(
        out_buf, LIUQIN_SC_MSG_HELLO_RSP, rsp->flags, rsp->request_id,
        LIUQIN_SC_HELLO_RSP_BODY_BYTES);
    if (st != LIUQIN_SC_OK) {
        return st;
    }
    *out_len = total;
    return LIUQIN_SC_OK;
}

static inline LiuqinScStatus liuqin_sc_decode_hello_rsp(const uint8_t *buf,
                                                        size_t buf_len,
                                                        LiuqinScHelloRsp *out_rsp)
{
    if (!buf || !out_rsp) {
        return LIUQIN_SC_ERR_INVALID_ARG;
    }
    lq_sc_memzero(out_rsp, sizeof(*out_rsp));

    LiuqinScFrameHeader hdr;
    const LiuqinScStatus st = lq_sc_verify_frame(buf, buf_len, LIUQIN_SC_MSG_HELLO_RSP, &hdr);
    if (st != LIUQIN_SC_OK) {
        return st;
    }
    if (hdr.payload_bytes != LIUQIN_SC_HELLO_RSP_BODY_BYTES) {
        return LIUQIN_SC_ERR_BOUNDS;
    }

    const uint8_t *p = buf + LIUQIN_SC_IPC_HDR_BYTES;
    const uint32_t gpu_id  = lq_sc_rd32_le(p + 4u);
    const uint32_t max_air = lq_sc_rd32_le(p + 20u);
    if (gpu_id == 0u || max_air > LIUQIN_SC_IPC_MAX_AIR_BYTES) {
        return LIUQIN_SC_ERR_BOUNDS;
    }

    out_rsp->request_id      = hdr.request_id;
    out_rsp->flags           = hdr.flags;
    out_rsp->status          = (int32_t)lq_sc_rd32_le(p + 0u);
    out_rsp->gpu_id          = gpu_id;
    out_rsp->ir3_isa_gen     = lq_sc_rd32_le(p + 8u);
    out_rsp->nir_ir3_abi_rev = lq_sc_rd32_le(p + 12u);
    out_rsp->server_caps     = lq_sc_rd32_le(p + 16u);
    out_rsp->max_air_bytes   = max_air;
    return LIUQIN_SC_OK;
}

/* -------------------------------------------------------------------------
 * COMPILE_REQ encode & decode
 * ------------------------------------------------------------------------- */

static inline LiuqinScStatus liuqin_sc_encode_compile_req(const LiuqinScCompileReq *req,
                                                          uint8_t *out_buf,
                                                          size_t out_cap,
                                                          size_t *out_len)
{
    if (!req || !out_buf || !out_len) {
        return LIUQIN_SC_ERR_INVALID_ARG;
    }

    LiuqinScStatus st = liuqin_sc_validate_pipeline_state(&req->state);
    if (st != LIUQIN_SC_OK) {
        return st;
    }
    st = liuqin_sc_validate_entry_name(req->entry_name, req->entry_len);
    if (st != LIUQIN_SC_OK) {
        return st;
    }
    if (!req->air_data || req->air_bytes == 0u || req->air_bytes > LIUQIN_SC_IPC_MAX_AIR_BYTES) {
        return LIUQIN_SC_ERR_BOUNDS;
    }

    LiuqinScSpecConst sorted[LIUQIN_SC_IPC_MAX_SPEC_CONSTS];
    st = liuqin_sc_validate_and_sort_specs(req->spec_consts, req->spec_count, sorted);
    if (st != LIUQIN_SC_OK) {
        return st;
    }

    const uint64_t spec_bytes = (uint64_t)req->spec_count * (uint64_t)LIUQIN_SC_SPEC_CONST_WIRE_BYTES;
    const uint64_t payload64  = (uint64_t)LIUQIN_SC_COMPILE_REQ_BODY_BYTES
                              + (uint64_t)req->entry_len
                              + spec_bytes
                              + (uint64_t)req->air_bytes;
    if (payload64 > (uint64_t)LIUQIN_SC_IPC_MAX_PAYLOAD_BYTES) {
        return LIUQIN_SC_ERR_BOUNDS;
    }

    const size_t total = (size_t)LIUQIN_SC_IPC_HDR_BYTES + (size_t)payload64;
    if (out_cap < total) {
        return LIUQIN_SC_ERR_TOO_SMALL;
    }

    uint8_t *p = out_buf + LIUQIN_SC_IPC_HDR_BYTES;
    lq_sc_wr32_le(p + 0u,  req->state.gpu_id);
    lq_sc_wr32_le(p + 4u,  req->state.nir_ir3_abi_rev);
    lq_sc_wr32_le(p + 8u,  req->state.compiler_flags);
    p[12] = req->state.stage;
    p[13] = req->state.ubwc_version;
    p[14] = req->state.ubwc_enabled;
    p[15] = req->state.msaa_samples;
    p[16] = req->state.sample_shading;
    p[17] = req->state.gmem_tile_mode;
    p[18] = req->state.color_rt_mask;
    p[19] = req->state.fast_math;
    lq_sc_wr32_le(p + 20u, req->entry_len);
    lq_sc_wr32_le(p + 24u, req->spec_count);
    lq_sc_wr32_le(p + 28u, req->air_bytes);

    size_t off = LIUQIN_SC_COMPILE_REQ_BODY_BYTES;
    lq_sc_memcpy(p + off, req->entry_name, req->entry_len);
    off += req->entry_len;

    for (uint32_t i = 0u; i < req->spec_count; ++i) {
        lq_sc_wr32_le(p + off + 0u, sorted[i].index);
        lq_sc_wr32_le(p + off + 4u, sorted[i].type_tag);
        lq_sc_wr64_le(p + off + 8u, sorted[i].raw_value);
        off += LIUQIN_SC_SPEC_CONST_WIRE_BYTES;
    }

    lq_sc_memcpy(p + off, req->air_data, req->air_bytes);

    st = lq_sc_finalize_frame(
        out_buf, LIUQIN_SC_MSG_COMPILE_REQ, req->flags, req->request_id, (uint32_t)payload64);
    if (st != LIUQIN_SC_OK) {
        return st;
    }
    *out_len = total;
    return LIUQIN_SC_OK;
}

static inline LiuqinScStatus liuqin_sc_decode_compile_req(const uint8_t *buf,
                                                          size_t buf_len,
                                                          LiuqinScCompileReq *out_req)
{
    if (!buf || !out_req) {
        return LIUQIN_SC_ERR_INVALID_ARG;
    }
    lq_sc_memzero(out_req, sizeof(*out_req));

    LiuqinScFrameHeader hdr;
    LiuqinScStatus st = lq_sc_verify_frame(buf, buf_len, LIUQIN_SC_MSG_COMPILE_REQ, &hdr);
    if (st != LIUQIN_SC_OK) {
        return st;
    }
    if (hdr.payload_bytes < LIUQIN_SC_COMPILE_REQ_BODY_BYTES) {
        return LIUQIN_SC_ERR_TOO_SMALL;
    }

    const uint8_t *p = buf + LIUQIN_SC_IPC_HDR_BYTES;
    LiuqinScPipelineState ps;
    lq_sc_memzero(&ps, sizeof(ps));
    ps.gpu_id          = lq_sc_rd32_le(p + 0u);
    ps.nir_ir3_abi_rev = lq_sc_rd32_le(p + 4u);
    ps.compiler_flags  = lq_sc_rd32_le(p + 8u);
    ps.stage           = p[12];
    ps.ubwc_version    = p[13];
    ps.ubwc_enabled    = p[14];
    ps.msaa_samples    = p[15];
    ps.sample_shading  = p[16];
    ps.gmem_tile_mode  = p[17];
    ps.color_rt_mask   = p[18];
    ps.fast_math       = p[19];

    st = liuqin_sc_validate_pipeline_state(&ps);
    if (st != LIUQIN_SC_OK) {
        return st;
    }

    const uint32_t entry_len  = lq_sc_rd32_le(p + 20u);
    const uint32_t spec_count = lq_sc_rd32_le(p + 24u);
    const uint32_t air_bytes  = lq_sc_rd32_le(p + 28u);

    if (entry_len == 0u || entry_len > LIUQIN_SC_IPC_MAX_ENTRY_NAME) {
        return LIUQIN_SC_ERR_BAD_ENTRY_NAME;
    }
    if (spec_count > LIUQIN_SC_IPC_MAX_SPEC_CONSTS) {
        return LIUQIN_SC_ERR_BOUNDS;
    }
    if (air_bytes == 0u || air_bytes > LIUQIN_SC_IPC_MAX_AIR_BYTES) {
        return LIUQIN_SC_ERR_BOUNDS;
    }

    const uint64_t expected_payload = (uint64_t)LIUQIN_SC_COMPILE_REQ_BODY_BYTES
                                    + (uint64_t)entry_len
                                    + (uint64_t)spec_count * (uint64_t)LIUQIN_SC_SPEC_CONST_WIRE_BYTES
                                    + (uint64_t)air_bytes;
    if (expected_payload != (uint64_t)hdr.payload_bytes) {
        return LIUQIN_SC_ERR_BOUNDS;
    }

    size_t off = LIUQIN_SC_COMPILE_REQ_BODY_BYTES;
    const char *entry_ptr = (const char *)(p + off);
    st = liuqin_sc_validate_entry_name(entry_ptr, entry_len);
    if (st != LIUQIN_SC_OK) {
        return st;
    }
    off += entry_len;

    LiuqinScSpecConst raw_specs[LIUQIN_SC_IPC_MAX_SPEC_CONSTS];
    for (uint32_t i = 0u; i < spec_count; ++i) {
        raw_specs[i].index     = lq_sc_rd32_le(p + off + 0u);
        raw_specs[i].type_tag  = lq_sc_rd32_le(p + off + 4u);
        raw_specs[i].raw_value = lq_sc_rd64_le(p + off + 8u);
        off += LIUQIN_SC_SPEC_CONST_WIRE_BYTES;
    }

    LiuqinScSpecConst sorted[LIUQIN_SC_IPC_MAX_SPEC_CONSTS];
    st = liuqin_sc_validate_and_sort_specs(raw_specs, spec_count, sorted);
    if (st != LIUQIN_SC_OK) {
        return st;
    }

    out_req->request_id = hdr.request_id;
    out_req->flags      = hdr.flags;
    out_req->state      = ps;
    out_req->entry_name = entry_ptr;
    out_req->entry_len  = entry_len;
    out_req->spec_count = spec_count;
    for (uint32_t i = 0u; i < spec_count; ++i) {
        out_req->spec_consts[i] = sorted[i];
    }
    out_req->air_data  = p + off;
    out_req->air_bytes = air_bytes;
    return LIUQIN_SC_OK;
}

/* -------------------------------------------------------------------------
 * COMPILE_RSP / CACHE_QUERY_RSP encode & decode
 * ------------------------------------------------------------------------- */

static inline LiuqinScStatus liuqin_sc_encode_compile_rsp(const LiuqinScCompileRsp *rsp,
                                                          uint8_t *out_buf,
                                                          size_t out_cap,
                                                          size_t *out_len)
{
    if (!rsp || !out_buf || !out_len) {
        return LIUQIN_SC_ERR_INVALID_ARG;
    }

    const uint32_t msg_type = (rsp->msg_type == LIUQIN_SC_MSG_CACHE_QUERY_RSP)
                                  ? LIUQIN_SC_MSG_CACHE_QUERY_RSP
                                  : LIUQIN_SC_MSG_COMPILE_RSP;

    if (rsp->gpu_id == 0u ||
        rsp->full_regs > LIUQIN_SC_A730_MAX_FULL_REGS ||
        rsp->half_regs > LIUQIN_SC_A730_MAX_HALF_REGS ||
        rsp->shared_mem_bytes > LIUQIN_SC_A730_MAX_SHARED_MEM) {
        return LIUQIN_SC_ERR_BAD_STATE;
    }

    if (rsp->ir3_bytes > LIUQIN_SC_IPC_MAX_IR3_BYTES ||
        rsp->diag_bytes > LIUQIN_SC_IPC_MAX_DIAG_BYTES) {
        return LIUQIN_SC_ERR_BOUNDS;
    }
    if (rsp->ir3_bytes > 0u && !rsp->ir3_binary) {
        return LIUQIN_SC_ERR_INVALID_ARG;
    }
    if (rsp->diag_bytes > 0u && !rsp->diag_text) {
        return LIUQIN_SC_ERR_INVALID_ARG;
    }
    if (rsp->compile_status == LIUQIN_SC_OK) {
        if (rsp->ir3_bytes < LIUQIN_SC_IR3_INSN_BYTES ||
            (rsp->ir3_bytes % LIUQIN_SC_IR3_INSN_BYTES) != 0u) {
            return LIUQIN_SC_ERR_BAD_IR3_ALIGN;
        }
    } else if (rsp->ir3_bytes != 0u && (rsp->ir3_bytes % LIUQIN_SC_IR3_INSN_BYTES) != 0u) {
        return LIUQIN_SC_ERR_BAD_IR3_ALIGN;
    }

    const uint64_t payload64 = (uint64_t)LIUQIN_SC_COMPILE_RSP_BODY_BYTES
                             + (uint64_t)rsp->ir3_bytes
                             + (uint64_t)rsp->diag_bytes;
    if (payload64 > (uint64_t)LIUQIN_SC_IPC_MAX_PAYLOAD_BYTES) {
        return LIUQIN_SC_ERR_BOUNDS;
    }

    const size_t total = (size_t)LIUQIN_SC_IPC_HDR_BYTES + (size_t)payload64;
    if (out_cap < total) {
        return LIUQIN_SC_ERR_TOO_SMALL;
    }

    uint8_t *p = out_buf + LIUQIN_SC_IPC_HDR_BYTES;
    lq_sc_wr32_le(p + 0u,  (uint32_t)rsp->compile_status);
    lq_sc_wr32_le(p + 4u,  rsp->gpu_id);
    lq_sc_memcpy(p + 8u, rsp->cache_key, 32u);
    lq_sc_wr32_le(p + 40u, rsp->ir3_bytes);
    lq_sc_wr32_le(p + 44u, rsp->diag_bytes);
    lq_sc_wr32_le(p + 48u, rsp->full_regs);
    lq_sc_wr32_le(p + 52u, rsp->half_regs);
    lq_sc_wr32_le(p + 56u, rsp->const_len_vec4);
    lq_sc_wr32_le(p + 60u, rsp->shared_mem_bytes);
    lq_sc_wr32_le(p + 64u, rsp->branchstack);
    lq_sc_wr32_le(p + 68u, rsp->cache_hit ? 1u : 0u);
    lq_sc_wr64_le(p + 72u, rsp->compile_time_us);

    size_t off = LIUQIN_SC_COMPILE_RSP_BODY_BYTES;
    if (rsp->ir3_bytes > 0u) {
        lq_sc_memcpy(p + off, rsp->ir3_binary, rsp->ir3_bytes);
        off += rsp->ir3_bytes;
    }
    if (rsp->diag_bytes > 0u) {
        lq_sc_memcpy(p + off, rsp->diag_text, rsp->diag_bytes);
    }

    const LiuqinScStatus st = lq_sc_finalize_frame(
        out_buf, msg_type, rsp->flags, rsp->request_id, (uint32_t)payload64);
    if (st != LIUQIN_SC_OK) {
        return st;
    }
    *out_len = total;
    return LIUQIN_SC_OK;
}

static inline LiuqinScStatus liuqin_sc_decode_compile_rsp(const uint8_t *buf,
                                                          size_t buf_len,
                                                          LiuqinScCompileRsp *out_rsp)
{
    if (!buf || !out_rsp) {
        return LIUQIN_SC_ERR_INVALID_ARG;
    }
    lq_sc_memzero(out_rsp, sizeof(*out_rsp));

    LiuqinScFrameHeader hdr;
    const LiuqinScStatus st = lq_sc_verify_frame(buf, buf_len, 0u, &hdr);
    if (st != LIUQIN_SC_OK) {
        return st;
    }
    if (hdr.msg_type != LIUQIN_SC_MSG_COMPILE_RSP &&
        hdr.msg_type != LIUQIN_SC_MSG_CACHE_QUERY_RSP) {
        return LIUQIN_SC_ERR_BAD_MSG_TYPE;
    }
    if (hdr.payload_bytes < LIUQIN_SC_COMPILE_RSP_BODY_BYTES) {
        return LIUQIN_SC_ERR_TOO_SMALL;
    }

    const uint8_t *p = buf + LIUQIN_SC_IPC_HDR_BYTES;
    const int32_t  compile_status   = (int32_t)lq_sc_rd32_le(p + 0u);
    const uint32_t gpu_id           = lq_sc_rd32_le(p + 4u);
    const uint32_t ir3_bytes        = lq_sc_rd32_le(p + 40u);
    const uint32_t diag_bytes       = lq_sc_rd32_le(p + 44u);
    const uint32_t full_regs        = lq_sc_rd32_le(p + 48u);
    const uint32_t half_regs        = lq_sc_rd32_le(p + 52u);
    const uint32_t const_len_vec4   = lq_sc_rd32_le(p + 56u);
    const uint32_t shared_mem_bytes = lq_sc_rd32_le(p + 60u);
    const uint32_t branchstack      = lq_sc_rd32_le(p + 64u);
    const uint32_t cache_hit_raw    = lq_sc_rd32_le(p + 68u);
    const uint64_t compile_time_us  = lq_sc_rd64_le(p + 72u);

    if (gpu_id == 0u ||
        full_regs > LIUQIN_SC_A730_MAX_FULL_REGS ||
        half_regs > LIUQIN_SC_A730_MAX_HALF_REGS ||
        shared_mem_bytes > LIUQIN_SC_A730_MAX_SHARED_MEM ||
        cache_hit_raw > 1u) {
        return LIUQIN_SC_ERR_BAD_STATE;
    }
    if (ir3_bytes > LIUQIN_SC_IPC_MAX_IR3_BYTES ||
        diag_bytes > LIUQIN_SC_IPC_MAX_DIAG_BYTES) {
        return LIUQIN_SC_ERR_BOUNDS;
    }
    if (compile_status == LIUQIN_SC_OK) {
        if (ir3_bytes < LIUQIN_SC_IR3_INSN_BYTES ||
            (ir3_bytes % LIUQIN_SC_IR3_INSN_BYTES) != 0u) {
            return LIUQIN_SC_ERR_BAD_IR3_ALIGN;
        }
    } else if (ir3_bytes != 0u && (ir3_bytes % LIUQIN_SC_IR3_INSN_BYTES) != 0u) {
        return LIUQIN_SC_ERR_BAD_IR3_ALIGN;
    }

    const uint64_t expected_payload = (uint64_t)LIUQIN_SC_COMPILE_RSP_BODY_BYTES
                                    + (uint64_t)ir3_bytes
                                    + (uint64_t)diag_bytes;
    if (expected_payload != (uint64_t)hdr.payload_bytes) {
        return LIUQIN_SC_ERR_BOUNDS;
    }

    out_rsp->request_id       = hdr.request_id;
    out_rsp->flags            = hdr.flags;
    out_rsp->msg_type         = hdr.msg_type;
    out_rsp->compile_status   = compile_status;
    out_rsp->gpu_id           = gpu_id;
    lq_sc_memcpy(out_rsp->cache_key, p + 8u, 32u);
    out_rsp->ir3_binary       = (ir3_bytes > 0u) ? (p + LIUQIN_SC_COMPILE_RSP_BODY_BYTES) : NULL;
    out_rsp->ir3_bytes        = ir3_bytes;
    out_rsp->diag_text        = (diag_bytes > 0u)
                                    ? (const char *)(p + LIUQIN_SC_COMPILE_RSP_BODY_BYTES + ir3_bytes)
                                    : NULL;
    out_rsp->diag_bytes       = diag_bytes;
    out_rsp->full_regs        = full_regs;
    out_rsp->half_regs        = half_regs;
    out_rsp->const_len_vec4   = const_len_vec4;
    out_rsp->shared_mem_bytes = shared_mem_bytes;
    out_rsp->branchstack      = branchstack;
    out_rsp->cache_hit        = (cache_hit_raw != 0u);
    out_rsp->compile_time_us  = compile_time_us;
    return LIUQIN_SC_OK;
}

/* -------------------------------------------------------------------------
 * CACHE_QUERY_REQ encode & decode
 * ------------------------------------------------------------------------- */

static inline LiuqinScStatus liuqin_sc_encode_cache_query_req(const LiuqinScCacheQueryReq *req,
                                                              uint8_t *out_buf,
                                                              size_t out_cap,
                                                              size_t *out_len)
{
    if (!req || !out_buf || !out_len) {
        return LIUQIN_SC_ERR_INVALID_ARG;
    }
    if (req->gpu_id == 0u) {
        return LIUQIN_SC_ERR_BAD_STATE;
    }
    const size_t total = (size_t)LIUQIN_SC_IPC_HDR_BYTES + (size_t)LIUQIN_SC_CACHE_QRY_BODY_BYTES;
    if (out_cap < total) {
        return LIUQIN_SC_ERR_TOO_SMALL;
    }

    uint8_t *p = out_buf + LIUQIN_SC_IPC_HDR_BYTES;
    lq_sc_wr32_le(p + 0u, req->gpu_id);
    lq_sc_wr32_le(p + 4u, req->nir_ir3_abi_rev);
    lq_sc_memcpy(p + 8u, req->cache_key, 32u);

    const LiuqinScStatus st = lq_sc_finalize_frame(
        out_buf, LIUQIN_SC_MSG_CACHE_QUERY_REQ, req->flags, req->request_id,
        LIUQIN_SC_CACHE_QRY_BODY_BYTES);
    if (st != LIUQIN_SC_OK) {
        return st;
    }
    *out_len = total;
    return LIUQIN_SC_OK;
}

static inline LiuqinScStatus liuqin_sc_decode_cache_query_req(const uint8_t *buf,
                                                              size_t buf_len,
                                                              LiuqinScCacheQueryReq *out_req)
{
    if (!buf || !out_req) {
        return LIUQIN_SC_ERR_INVALID_ARG;
    }
    lq_sc_memzero(out_req, sizeof(*out_req));

    LiuqinScFrameHeader hdr;
    const LiuqinScStatus st =
        lq_sc_verify_frame(buf, buf_len, LIUQIN_SC_MSG_CACHE_QUERY_REQ, &hdr);
    if (st != LIUQIN_SC_OK) {
        return st;
    }
    if (hdr.payload_bytes != LIUQIN_SC_CACHE_QRY_BODY_BYTES) {
        return LIUQIN_SC_ERR_BOUNDS;
    }

    const uint8_t *p = buf + LIUQIN_SC_IPC_HDR_BYTES;
    const uint32_t gpu_id = lq_sc_rd32_le(p + 0u);
    if (gpu_id == 0u) {
        return LIUQIN_SC_ERR_BAD_STATE;
    }

    out_req->request_id      = hdr.request_id;
    out_req->flags           = hdr.flags;
    out_req->gpu_id          = gpu_id;
    out_req->nir_ir3_abi_rev = lq_sc_rd32_le(p + 4u);
    lq_sc_memcpy(out_req->cache_key, p + 8u, 32u);
    return LIUQIN_SC_OK;
}

#ifdef __cplusplus
}
#endif

#endif /* LIUQIN_SHADER_COMPILER_IPC_H */
