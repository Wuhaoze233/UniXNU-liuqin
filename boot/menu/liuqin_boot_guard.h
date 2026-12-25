/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Xiaomi Pad 6 Pro (liuqin, Qualcomm SM8475) Phase 4 Stage 0 Boot Guard,
 * Read-Only BOOT.BIN Overlay Verifier, and Touch + Volume-Key Menu Logic.
 *
 * Pure C11 / C++17 header-only implementation:
 *   - Zero dynamic allocation, zero floating point, zero libc <string.h> dependency
 *   - Compatible with UEFI EDK2 (UniXNUPkg), XNU (-mkernel), and Linux host tests
 *   - Persistent macos_nvram boot-guard record ('LQBG', CRC32, A/B slots, 3-strike guard)
 *   - Deterministic 3-strike automatic boot-failure fallback (LKG slot -> Android HyperOS 3)
 *   - FIPS 180-4 SHA-256 + BOOT.BIN read-only overlay header verifier
 *   - Portrait (1800x2880) & Landscape (2880x1800) Stage 0 touch hit-tester & volume-key FSM
 */

#ifndef LIUQIN_BOOT_GUARD_H
#define LIUQIN_BOOT_GUARD_H

#if defined(LIUQIN_BOOT_GUARD_EDK2)
#include <Base.h>
typedef UINT8   lq_u8_t;
typedef UINT16  lq_u16_t;
typedef UINT32  lq_u32_t;
typedef UINT64  lq_u64_t;
typedef UINTN   lq_size_t;
typedef BOOLEAN lq_bool_t;
#define LQ_TRUE  TRUE
#define LQ_FALSE FALSE
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef uint8_t  lq_u8_t;
typedef uint16_t lq_u16_t;
typedef uint32_t lq_u32_t;
typedef uint64_t lq_u64_t;
typedef size_t   lq_size_t;
typedef bool     lq_bool_t;
#define LQ_TRUE  true
#define LQ_FALSE false
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------
 * Constants aligned with boards/liuqin/board.toml
 * ------------------------------------------------------------------------- */

#define LIUQIN_BOOT_GUARD_MAGIC          0x4742514Cu /* 'L','Q','B','G' little-endian */
#define LIUQIN_BOOT_GUARD_VERSION        1u
#define LIUQIN_BOOT_GUARD_RECORD_BYTES   96u
#define LIUQIN_BOOT_GUARD_DEFAULT_MAX    3u
#define LIUQIN_BOOT_GUARD_MIN_MAX        1u
#define LIUQIN_BOOT_GUARD_MAX_ALLOWED    10u

#define LIUQIN_BOOT_BIN_MAGIC            0x4E42514Cu /* 'L','Q','B','N' little-endian */
#define LIUQIN_BOOT_BIN_VERSION          1u
#define LIUQIN_BOOT_BIN_HEADER_BYTES     64u
#define LIUQIN_BOOT_BIN_MAX_PAYLOAD      (64u * 1024u * 1024u) /* 64 MiB upper bound */
#define LIUQIN_BOOT_BIN_FLAG_READONLY    (1u << 0)
#define LIUQIN_BOOT_BIN_FLAG_SLOT_B      (1u << 1)

#define LIUQIN_BOARD_ID_EXPECTED         0x10008u
#define LIUQIN_SOC_ID_EXPECTED           531u

#define LIUQIN_STAGE0_PORTRAIT_W         1800u
#define LIUQIN_STAGE0_PORTRAIT_H         2880u
#define LIUQIN_STAGE0_LANDSCAPE_W        2880u
#define LIUQIN_STAGE0_LANDSCAPE_H        1800u
#define LIUQIN_STAGE0_TARGET_COUNT       4u

/* Boot guard persistent flags */
#define LIUQIN_BOOT_FLAG_SAFE_MODE       (1u << 0) /* -x */
#define LIUQIN_BOOT_FLAG_VERBOSE         (1u << 1) /* -v */
#define LIUQIN_BOOT_FLAG_PLATFORM_SLEEP  (1u << 2) /* platform-sleep=1 */
#define LIUQIN_BOOT_FLAG_TOUCH_FW_TIANMA (1u << 3) /* touch-fw=1 (else 0=CSOT) */
#define LIUQIN_BOOT_FLAG_TOUCH_FW_VALID  (1u << 4) /* touch-fw explicitly pinned */
#define LIUQIN_BOOT_FLAG_FORCE_MENU      (1u << 5) /* hold Stage 0 menu */
#define LIUQIN_BOOT_FLAG_KNOWN_MASK      0x3Fu

/* Slot health bitmask */
#define LIUQIN_SLOT_HEALTH_A             (1u << 0)
#define LIUQIN_SLOT_HEALTH_B             (1u << 1)

/* -------------------------------------------------------------------------
 * Enumerations & data structures
 * ------------------------------------------------------------------------- */

typedef enum LiuqinBootTarget {
    LIUQIN_BOOT_TARGET_MACOS           = 0u,
    LIUQIN_BOOT_TARGET_ANDROID_HYPEROS = 1u,
    LIUQIN_BOOT_TARGET_MACOS_SAFE_MODE = 2u,
    LIUQIN_BOOT_TARGET_UEFI_RECOVERY   = 3u
} LiuqinBootTarget;

typedef enum LiuqinBootSlot {
    LIUQIN_BOOT_SLOT_A = 0u,
    LIUQIN_BOOT_SLOT_B = 1u
} LiuqinBootSlot;

typedef enum LiuqinFallbackReason {
    LIUQIN_FALLBACK_NONE              = 0u,
    LIUQIN_FALLBACK_STRIKE_SLOT_SWITCH = 1u,
    LIUQIN_FALLBACK_STRIKE_ANDROID    = 2u,
    LIUQIN_FALLBACK_OVERLAY_INVALID   = 3u,
    LIUQIN_FALLBACK_RECORD_CORRUPT    = 4u,
    LIUQIN_FALLBACK_USER_SAFE_MODE    = 5u
} LiuqinFallbackReason;

typedef enum LiuqinGuardStatus {
    LIUQIN_GUARD_OK                = 0,
    LIUQIN_GUARD_ERR_NULL          = -1,
    LIUQIN_GUARD_ERR_TOO_SMALL     = -2,
    LIUQIN_GUARD_ERR_BAD_MAGIC     = -3,
    LIUQIN_GUARD_ERR_BAD_VERSION   = -4,
    LIUQIN_GUARD_ERR_BAD_SIZE      = -5,
    LIUQIN_GUARD_ERR_BAD_CRC       = -6,
    LIUQIN_GUARD_ERR_BAD_FIELD     = -7,
    LIUQIN_GUARD_ERR_BAD_BOARD     = -8,
    LIUQIN_GUARD_ERR_NOT_READONLY  = -9,
    LIUQIN_GUARD_ERR_PAYLOAD_HASH  = -10,
    LIUQIN_GUARD_ERR_IMAGE_HASH    = -11
} LiuqinGuardStatus;

typedef struct LiuqinBootGuardRecord {
    lq_u32_t magic;
    lq_u16_t version;
    lq_u16_t record_size;
    lq_u8_t  default_target;
    lq_u8_t  active_slot;
    lq_u8_t  boot_attempts;
    lq_u8_t  max_attempts;
    lq_u8_t  last_known_good_target;
    lq_u8_t  last_known_good_slot;
    lq_u8_t  fallback_reason;
    lq_u8_t  slot_health_mask;
    lq_u32_t flags;
    lq_u64_t boot_sequence;
    lq_u8_t  boot_bin_sha256[32];
    lq_u32_t crc32;
} LiuqinBootGuardRecord;

typedef struct LiuqinBootDecision {
    LiuqinBootTarget     target;
    LiuqinBootSlot       slot;
    lq_u8_t              attempt_number;
    lq_bool_t            fallback_triggered;
    lq_bool_t            nvram_dirty;
    LiuqinFallbackReason fallback_reason;
    lq_u32_t             effective_flags;
} LiuqinBootDecision;

typedef struct LiuqinBootBinHeader {
    lq_u32_t magic;
    lq_u16_t header_version;
    lq_u16_t header_size;
    lq_u32_t flags;
    lq_u32_t payload_size;
    lq_u32_t board_id;
    lq_u32_t soc_id;
    lq_u8_t  payload_sha256[32];
    lq_u32_t reserved;
    lq_u32_t header_crc32;
} LiuqinBootBinHeader;

typedef struct LiuqinTouchRect {
    lq_u32_t         x;
    lq_u32_t         y;
    lq_u32_t         width;
    lq_u32_t         height;
    LiuqinBootTarget target;
    const char      *title;
} LiuqinTouchRect;

typedef struct LiuqinStage0Layout {
    lq_u32_t        screen_width;
    lq_u32_t        screen_height;
    lq_bool_t       is_landscape;
    LiuqinTouchRect buttons[LIUQIN_STAGE0_TARGET_COUNT];
} LiuqinStage0Layout;

typedef enum LiuqinStage0Key {
    LIUQIN_KEY_NONE          = 0u,
    LIUQIN_KEY_VOL_UP        = 1u,
    LIUQIN_KEY_VOL_DOWN      = 2u,
    LIUQIN_KEY_POWER_CONFIRM = 3u,
    LIUQIN_KEY_ESC_PAUSE     = 4u
} LiuqinStage0Key;

typedef struct LiuqinStage0MenuState {
    lq_u32_t         selected_index;
    LiuqinBootTarget selected_target;
    lq_u32_t         remaining_ms;
    lq_bool_t        countdown_paused;
    lq_bool_t        confirmed;
    lq_bool_t        touched_once;
} LiuqinStage0MenuState;

/* -------------------------------------------------------------------------
 * Freestanding byte & little-endian helpers (no libc string.h dependency)
 * ------------------------------------------------------------------------- */

static inline void lq_bg_memzero(void *dst, lq_size_t len)
{
    lq_u8_t *p = (lq_u8_t *)dst;
    for (lq_size_t i = 0u; i < len; ++i) {
        p[i] = 0u;
    }
}

static inline void lq_bg_memcpy(void *dst, const void *src, lq_size_t len)
{
    lq_u8_t *d = (lq_u8_t *)dst;
    const lq_u8_t *s = (const lq_u8_t *)src;
    for (lq_size_t i = 0u; i < len; ++i) {
        d[i] = s[i];
    }
}

static inline lq_bool_t lq_bg_ct_eq(const lq_u8_t *a, const lq_u8_t *b, lq_size_t len)
{
    lq_u8_t diff = 0u;
    for (lq_size_t i = 0u; i < len; ++i) {
        diff |= (lq_u8_t)(a[i] ^ b[i]);
    }
    return diff == 0u ? LQ_TRUE : LQ_FALSE;
}

static inline void lq_bg_wr16_le(lq_u8_t *p, lq_u16_t v)
{
    p[0] = (lq_u8_t)(v & 0xFFu);
    p[1] = (lq_u8_t)((v >> 8u) & 0xFFu);
}

static inline void lq_bg_wr32_le(lq_u8_t *p, lq_u32_t v)
{
    p[0] = (lq_u8_t)(v & 0xFFu);
    p[1] = (lq_u8_t)((v >> 8u) & 0xFFu);
    p[2] = (lq_u8_t)((v >> 16u) & 0xFFu);
    p[3] = (lq_u8_t)((v >> 24u) & 0xFFu);
}

static inline void lq_bg_wr64_le(lq_u8_t *p, lq_u64_t v)
{
    lq_bg_wr32_le(p, (lq_u32_t)(v & 0xFFFFFFFFULL));
    lq_bg_wr32_le(p + 4u, (lq_u32_t)((v >> 32u) & 0xFFFFFFFFULL));
}

static inline lq_u16_t lq_bg_rd16_le(const lq_u8_t *p)
{
    return (lq_u16_t)((lq_u16_t)p[0] | ((lq_u16_t)p[1] << 8u));
}

static inline lq_u32_t lq_bg_rd32_le(const lq_u8_t *p)
{
    return ((lq_u32_t)p[0]) |
           ((lq_u32_t)p[1] << 8u) |
           ((lq_u32_t)p[2] << 16u) |
           ((lq_u32_t)p[3] << 24u);
}

static inline lq_u64_t lq_bg_rd64_le(const lq_u8_t *p)
{
    return ((lq_u64_t)lq_bg_rd32_le(p)) |
           (((lq_u64_t)lq_bg_rd32_le(p + 4u)) << 32u);
}

static inline lq_u32_t lq_bg_rd32_be(const lq_u8_t *p)
{
    return (((lq_u32_t)p[0]) << 24u) |
           (((lq_u32_t)p[1]) << 16u) |
           (((lq_u32_t)p[2]) << 8u)  |
           ((lq_u32_t)p[3]);
}

static inline void lq_bg_wr32_be(lq_u8_t *p, lq_u32_t v)
{
    p[0] = (lq_u8_t)((v >> 24u) & 0xFFu);
    p[1] = (lq_u8_t)((v >> 16u) & 0xFFu);
    p[2] = (lq_u8_t)((v >> 8u) & 0xFFu);
    p[3] = (lq_u8_t)(v & 0xFFu);
}

/* -------------------------------------------------------------------------
 * IEEE 802.3 CRC-32 (reflected polynomial 0xEDB88320, tableless)
 * ------------------------------------------------------------------------- */

static inline lq_u32_t liuqin_boot_guard_crc32(const lq_u8_t *data, lq_size_t len)
{
    lq_u32_t crc = 0xFFFFFFFFu;
    for (lq_size_t i = 0u; i < len; ++i) {
        crc ^= (lq_u32_t)data[i];
        for (lq_u32_t bit = 0u; bit < 8u; ++bit) {
            const lq_u32_t mask = (lq_u32_t)(0u - (crc & 1u));
            crc = (crc >> 1u) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

/* -------------------------------------------------------------------------
 * FIPS 180-4 SHA-256 (zero dynamic allocation, freestanding)
 * ------------------------------------------------------------------------- */

typedef struct LiuqinSha256Ctx {
    lq_u32_t state[8];
    lq_u64_t total_bytes;
    lq_u8_t  buf[64];
    lq_u32_t buf_len;
} LiuqinSha256Ctx;

static inline lq_u32_t lq_sha_rotr(lq_u32_t x, lq_u32_t n)
{
    return (x >> n) | (x << (32u - n));
}

static inline void lq_sha256_compress(lq_u32_t state[8], const lq_u8_t block[64])
{
    static const lq_u32_t k[64] = {
        0x428A2F98u, 0x71374491u, 0xB5C0FBCFu, 0xE9B5DBA5u,
        0x3956C25Bu, 0x59F111F1u, 0x923F82A4u, 0xAB1C5ED5u,
        0xD807AA98u, 0x12835B01u, 0x243185BEu, 0x550C7DC3u,
        0x72BE5D74u, 0x80DEB1FEu, 0x9BDC06A7u, 0xC19BF174u,
        0xE49B69C1u, 0xEFBE4786u, 0x0FC19DC6u, 0x240CA1CCu,
        0x2DE92C6Fu, 0x4A7484AAu, 0x5CB0A9DCu, 0x76F988DAu,
        0x983E5152u, 0xA831C66Du, 0xB00327C8u, 0xBF597FC7u,
        0xC6E00BF3u, 0xD5A79147u, 0x06CA6351u, 0x14292967u,
        0x27B70A85u, 0x2E1B2138u, 0x4D2C6DFCu, 0x53380D13u,
        0x650A7354u, 0x766A0ABBu, 0x81C2C92Eu, 0x92722C85u,
        0xA2BFE8A1u, 0xA81A664Bu, 0xC24B8B70u, 0xC76C51A3u,
        0xD192E819u, 0xD6990624u, 0xF40E3585u, 0x106AA070u,
        0x19A4C116u, 0x1E376C08u, 0x2748774Cu, 0x34B0BCB5u,
        0x391C0CB3u, 0x4ED8AA4Au, 0x5B9CCA4Fu, 0x682E6FF3u,
        0x748F82EEu, 0x78A5636Fu, 0x84C87814u, 0x8CC70208u,
        0x90BEFFFAu, 0xA4506CEBu, 0xBEF9A3F7u, 0xC67178F2u
    };

    lq_u32_t w[64];
    for (lq_u32_t i = 0u; i < 16u; ++i) {
        w[i] = lq_bg_rd32_be(block + (i * 4u));
    }
    for (lq_u32_t i = 16u; i < 64u; ++i) {
        const lq_u32_t s0 = lq_sha_rotr(w[i - 15u], 7u) ^ lq_sha_rotr(w[i - 15u], 18u) ^ (w[i - 15u] >> 3u);
        const lq_u32_t s1 = lq_sha_rotr(w[i - 2u], 17u) ^ lq_sha_rotr(w[i - 2u], 19u) ^ (w[i - 2u] >> 10u);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }

    lq_u32_t a = state[0];
    lq_u32_t b = state[1];
    lq_u32_t c = state[2];
    lq_u32_t d = state[3];
    lq_u32_t e = state[4];
    lq_u32_t f = state[5];
    lq_u32_t g = state[6];
    lq_u32_t h = state[7];

    for (lq_u32_t i = 0u; i < 64u; ++i) {
        const lq_u32_t S1 = lq_sha_rotr(e, 6u) ^ lq_sha_rotr(e, 11u) ^ lq_sha_rotr(e, 25u);
        const lq_u32_t ch = (e & f) ^ ((~e) & g);
        const lq_u32_t t1 = h + S1 + ch + k[i] + w[i];
        const lq_u32_t S0 = lq_sha_rotr(a, 2u) ^ lq_sha_rotr(a, 13u) ^ lq_sha_rotr(a, 22u);
        const lq_u32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const lq_u32_t t2 = S0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

static inline void liuqin_sha256_init(LiuqinSha256Ctx *ctx)
{
    ctx->state[0] = 0x6A09E667u;
    ctx->state[1] = 0xBB67AE85u;
    ctx->state[2] = 0x3C6EF372u;
    ctx->state[3] = 0xA54FF53Au;
    ctx->state[4] = 0x510E527Fu;
    ctx->state[5] = 0x9B05688Cu;
    ctx->state[6] = 0x1F83D9ABu;
    ctx->state[7] = 0x5BE0CD19u;
    ctx->total_bytes = 0ULL;
    ctx->buf_len = 0u;
    lq_bg_memzero(ctx->buf, sizeof(ctx->buf));
}

static inline void liuqin_sha256_update(LiuqinSha256Ctx *ctx, const lq_u8_t *data, lq_size_t len)
{
    if (!ctx || (!data && len > 0u)) {
        return;
    }
    ctx->total_bytes += (lq_u64_t)len;
    lq_size_t off = 0u;

    if (ctx->buf_len > 0u) {
        const lq_size_t need = 64u - (lq_size_t)ctx->buf_len;
        const lq_size_t take = (len < need) ? len : need;
        lq_bg_memcpy(ctx->buf + ctx->buf_len, data, take);
        ctx->buf_len += (lq_u32_t)take;
        off += take;
        if (ctx->buf_len == 64u) {
            lq_sha256_compress(ctx->state, ctx->buf);
            ctx->buf_len = 0u;
        }
    }

    while (off + 64u <= len) {
        lq_sha256_compress(ctx->state, data + off);
        off += 64u;
    }

    if (off < len) {
        const lq_size_t rem = len - off;
        lq_bg_memcpy(ctx->buf, data + off, rem);
        ctx->buf_len = (lq_u32_t)rem;
    }
}

static inline void liuqin_sha256_final(LiuqinSha256Ctx *ctx, lq_u8_t out[32])
{
    const lq_u64_t total_bits = ctx->total_bytes * 8ULL;
    ctx->buf[ctx->buf_len++] = 0x80u;
    if (ctx->buf_len > 56u) {
        while (ctx->buf_len < 64u) {
            ctx->buf[ctx->buf_len++] = 0u;
        }
        lq_sha256_compress(ctx->state, ctx->buf);
        ctx->buf_len = 0u;
    }
    while (ctx->buf_len < 56u) {
        ctx->buf[ctx->buf_len++] = 0u;
    }
    lq_bg_wr32_be(ctx->buf + 56u, (lq_u32_t)((total_bits >> 32u) & 0xFFFFFFFFULL));
    lq_bg_wr32_be(ctx->buf + 60u, (lq_u32_t)(total_bits & 0xFFFFFFFFULL));
    lq_sha256_compress(ctx->state, ctx->buf);

    for (lq_u32_t i = 0u; i < 8u; ++i) {
        lq_bg_wr32_be(out + (i * 4u), ctx->state[i]);
    }
}

static inline void liuqin_sha256(const lq_u8_t *data, lq_size_t len, lq_u8_t out[32])
{
    LiuqinSha256Ctx ctx;
    liuqin_sha256_init(&ctx);
    liuqin_sha256_update(&ctx, data, len);
    liuqin_sha256_final(&ctx, out);
}

/* -------------------------------------------------------------------------
 * Persistent macos_nvram boot-guard record serialize / deserialize
 * ------------------------------------------------------------------------- */

static inline lq_bool_t lq_valid_target(lq_u8_t t)
{
    return (t < LIUQIN_STAGE0_TARGET_COUNT) ? LQ_TRUE : LQ_FALSE;
}

static inline lq_bool_t lq_valid_slot(lq_u8_t s)
{
    return (s == (lq_u8_t)LIUQIN_BOOT_SLOT_A || s == (lq_u8_t)LIUQIN_BOOT_SLOT_B) ? LQ_TRUE : LQ_FALSE;
}

static inline void liuqin_boot_guard_init(LiuqinBootGuardRecord *rec)
{
    if (!rec) {
        return;
    }
    lq_bg_memzero(rec, sizeof(*rec));
    rec->magic                  = LIUQIN_BOOT_GUARD_MAGIC;
    rec->version                = LIUQIN_BOOT_GUARD_VERSION;
    rec->record_size            = LIUQIN_BOOT_GUARD_RECORD_BYTES;
    rec->default_target         = (lq_u8_t)LIUQIN_BOOT_TARGET_MACOS;
    rec->active_slot            = (lq_u8_t)LIUQIN_BOOT_SLOT_A;
    rec->boot_attempts          = 0u;
    rec->max_attempts           = LIUQIN_BOOT_GUARD_DEFAULT_MAX;
    rec->last_known_good_target = (lq_u8_t)LIUQIN_BOOT_TARGET_ANDROID_HYPEROS;
    rec->last_known_good_slot   = (lq_u8_t)LIUQIN_BOOT_SLOT_A;
    rec->fallback_reason        = (lq_u8_t)LIUQIN_FALLBACK_NONE;
    rec->slot_health_mask       = 0u;
    rec->flags                  = 0u;
    rec->boot_sequence          = 1ULL;
}

static inline LiuqinGuardStatus liuqin_boot_guard_validate_fields(const LiuqinBootGuardRecord *rec)
{
    if (!rec) {
        return LIUQIN_GUARD_ERR_NULL;
    }
    if (rec->magic != LIUQIN_BOOT_GUARD_MAGIC) {
        return LIUQIN_GUARD_ERR_BAD_MAGIC;
    }
    if (rec->version != LIUQIN_BOOT_GUARD_VERSION) {
        return LIUQIN_GUARD_ERR_BAD_VERSION;
    }
    if (rec->record_size != LIUQIN_BOOT_GUARD_RECORD_BYTES) {
        return LIUQIN_GUARD_ERR_BAD_SIZE;
    }
    if (!lq_valid_target(rec->default_target) ||
        !lq_valid_target(rec->last_known_good_target) ||
        !lq_valid_slot(rec->active_slot) ||
        !lq_valid_slot(rec->last_known_good_slot) ||
        rec->max_attempts < LIUQIN_BOOT_GUARD_MIN_MAX ||
        rec->max_attempts > LIUQIN_BOOT_GUARD_MAX_ALLOWED ||
        rec->fallback_reason > (lq_u8_t)LIUQIN_FALLBACK_USER_SAFE_MODE ||
        (rec->slot_health_mask & (lq_u8_t)(~(LIUQIN_SLOT_HEALTH_A | LIUQIN_SLOT_HEALTH_B))) != 0u ||
        (rec->flags & ~LIUQIN_BOOT_FLAG_KNOWN_MASK) != 0u) {
        return LIUQIN_GUARD_ERR_BAD_FIELD;
    }
    return LIUQIN_GUARD_OK;
}

static inline LiuqinGuardStatus liuqin_boot_guard_serialize(const LiuqinBootGuardRecord *rec,
                                                            lq_u8_t *out_buf,
                                                            lq_size_t out_len)
{
    if (!rec || !out_buf) {
        return LIUQIN_GUARD_ERR_NULL;
    }
    if (out_len < LIUQIN_BOOT_GUARD_RECORD_BYTES) {
        return LIUQIN_GUARD_ERR_TOO_SMALL;
    }
    const LiuqinGuardStatus st = liuqin_boot_guard_validate_fields(rec);
    if (st != LIUQIN_GUARD_OK) {
        return st;
    }

    lq_bg_memzero(out_buf, LIUQIN_BOOT_GUARD_RECORD_BYTES);
    lq_bg_wr32_le(out_buf + 0u,  rec->magic);
    lq_bg_wr16_le(out_buf + 4u,  rec->version);
    lq_bg_wr16_le(out_buf + 6u,  rec->record_size);
    out_buf[8]  = rec->default_target;
    out_buf[9]  = rec->active_slot;
    out_buf[10] = rec->boot_attempts;
    out_buf[11] = rec->max_attempts;
    out_buf[12] = rec->last_known_good_target;
    out_buf[13] = rec->last_known_good_slot;
    out_buf[14] = rec->fallback_reason;
    out_buf[15] = rec->slot_health_mask;
    lq_bg_wr32_le(out_buf + 16u, rec->flags);
    lq_bg_wr32_le(out_buf + 20u, 0u); /* reserved0 */
    lq_bg_wr64_le(out_buf + 24u, rec->boot_sequence);
    lq_bg_memcpy(out_buf + 32u, rec->boot_bin_sha256, 32u);
    /* Bytes [64..91] zero-filled reserved1 */
    const lq_u32_t crc = liuqin_boot_guard_crc32(out_buf, LIUQIN_BOOT_GUARD_RECORD_BYTES - 4u);
    lq_bg_wr32_le(out_buf + (LIUQIN_BOOT_GUARD_RECORD_BYTES - 4u), crc);
    return LIUQIN_GUARD_OK;
}

static inline LiuqinGuardStatus liuqin_boot_guard_deserialize(const lq_u8_t *in_buf,
                                                              lq_size_t in_len,
                                                              LiuqinBootGuardRecord *out_rec)
{
    if (!in_buf || !out_rec) {
        return LIUQIN_GUARD_ERR_NULL;
    }
    if (in_len < LIUQIN_BOOT_GUARD_RECORD_BYTES) {
        return LIUQIN_GUARD_ERR_TOO_SMALL;
    }

    const lq_u32_t magic = lq_bg_rd32_le(in_buf + 0u);
    if (magic != LIUQIN_BOOT_GUARD_MAGIC) {
        return LIUQIN_GUARD_ERR_BAD_MAGIC;
    }
    const lq_u16_t version = lq_bg_rd16_le(in_buf + 4u);
    if (version != LIUQIN_BOOT_GUARD_VERSION) {
        return LIUQIN_GUARD_ERR_BAD_VERSION;
    }
    const lq_u16_t rsize = lq_bg_rd16_le(in_buf + 6u);
    if (rsize != LIUQIN_BOOT_GUARD_RECORD_BYTES) {
        return LIUQIN_GUARD_ERR_BAD_SIZE;
    }

    const lq_u32_t stored_crc = lq_bg_rd32_le(in_buf + (LIUQIN_BOOT_GUARD_RECORD_BYTES - 4u));
    const lq_u32_t calc_crc   = liuqin_boot_guard_crc32(in_buf, LIUQIN_BOOT_GUARD_RECORD_BYTES - 4u);
    if (stored_crc != calc_crc) {
        return LIUQIN_GUARD_ERR_BAD_CRC;
    }

    LiuqinBootGuardRecord tmp;
    lq_bg_memzero(&tmp, sizeof(tmp));
    tmp.magic                  = magic;
    tmp.version                = version;
    tmp.record_size            = rsize;
    tmp.default_target         = in_buf[8];
    tmp.active_slot            = in_buf[9];
    tmp.boot_attempts          = in_buf[10];
    tmp.max_attempts           = in_buf[11];
    tmp.last_known_good_target = in_buf[12];
    tmp.last_known_good_slot   = in_buf[13];
    tmp.fallback_reason        = in_buf[14];
    tmp.slot_health_mask       = in_buf[15];
    tmp.flags                  = lq_bg_rd32_le(in_buf + 16u);
    tmp.boot_sequence          = lq_bg_rd64_le(in_buf + 24u);
    lq_bg_memcpy(tmp.boot_bin_sha256, in_buf + 32u, 32u);
    tmp.crc32                  = stored_crc;

    const LiuqinGuardStatus st = liuqin_boot_guard_validate_fields(&tmp);
    if (st != LIUQIN_GUARD_OK) {
        return st;
    }

    *out_rec = tmp;
    return LIUQIN_GUARD_OK;
}

/* Load the newest valid copy from A/B dual-redundant NVRAM sectors. */
static inline LiuqinGuardStatus liuqin_boot_guard_load_dual(const lq_u8_t *copy_a,
                                                            lq_size_t len_a,
                                                            const lq_u8_t *copy_b,
                                                            lq_size_t len_b,
                                                            LiuqinBootGuardRecord *out_rec)
{
    if (!out_rec) {
        return LIUQIN_GUARD_ERR_NULL;
    }
    LiuqinBootGuardRecord rec_a, rec_b;
    const LiuqinGuardStatus st_a = copy_a
                                       ? liuqin_boot_guard_deserialize(copy_a, len_a, &rec_a)
                                       : LIUQIN_GUARD_ERR_NULL;
    const LiuqinGuardStatus st_b = copy_b
                                       ? liuqin_boot_guard_deserialize(copy_b, len_b, &rec_b)
                                       : LIUQIN_GUARD_ERR_NULL;

    if (st_a == LIUQIN_GUARD_OK && st_b == LIUQIN_GUARD_OK) {
        *out_rec = (rec_b.boot_sequence > rec_a.boot_sequence) ? rec_b : rec_a;
        return LIUQIN_GUARD_OK;
    }
    if (st_a == LIUQIN_GUARD_OK) {
        *out_rec = rec_a;
        return LIUQIN_GUARD_OK;
    }
    if (st_b == LIUQIN_GUARD_OK) {
        *out_rec = rec_b;
        return LIUQIN_GUARD_OK;
    }
    return (st_a != LIUQIN_GUARD_ERR_NULL) ? st_a : st_b;
}

/* -------------------------------------------------------------------------
 * Deterministic 3-strike automatic boot-failure fallback state machine
 * ------------------------------------------------------------------------- */

static inline LiuqinGuardStatus liuqin_boot_guard_begin_boot(LiuqinBootGuardRecord *rec,
                                                             LiuqinBootTarget requested_target,
                                                             LiuqinBootDecision *out_decision)
{
    if (!rec || !out_decision) {
        return LIUQIN_GUARD_ERR_NULL;
    }
    const LiuqinGuardStatus st = liuqin_boot_guard_validate_fields(rec);
    if (st != LIUQIN_GUARD_OK) {
        return st;
    }
    if (!lq_valid_target((lq_u8_t)requested_target)) {
        return LIUQIN_GUARD_ERR_BAD_FIELD;
    }

    lq_bg_memzero(out_decision, sizeof(*out_decision));
    out_decision->slot            = (LiuqinBootSlot)rec->active_slot;
    out_decision->effective_flags = rec->flags;

    /* Non-macOS targets do not consume macOS boot-guard strikes. */
    if (requested_target == LIUQIN_BOOT_TARGET_ANDROID_HYPEROS ||
        requested_target == LIUQIN_BOOT_TARGET_UEFI_RECOVERY) {
        out_decision->target             = requested_target;
        out_decision->attempt_number     = rec->boot_attempts;
        out_decision->fallback_triggered = LQ_FALSE;
        out_decision->nvram_dirty        = LQ_FALSE;
        out_decision->fallback_reason    = LIUQIN_FALLBACK_NONE;
        return LIUQIN_GUARD_OK;
    }

    if (requested_target == LIUQIN_BOOT_TARGET_MACOS_SAFE_MODE) {
        out_decision->effective_flags |= (LIUQIN_BOOT_FLAG_SAFE_MODE | LIUQIN_BOOT_FLAG_VERBOSE);
        out_decision->effective_flags &= ~LIUQIN_BOOT_FLAG_PLATFORM_SLEEP;
    }

    /* Check if active slot already exhausted max_attempts (3 strikes). */
    if (rec->boot_attempts >= rec->max_attempts) {
        const lq_u8_t failing_slot = rec->active_slot;
        const lq_u8_t lkg_slot     = rec->last_known_good_slot;
        const lq_u8_t lkg_bit      = (lq_u8_t)(1u << lkg_slot);

        /* Mark the exhausted slot unhealthy. */
        rec->slot_health_mask &= (lq_u8_t)(~(1u << failing_slot));
        rec->boot_sequence++;

        if (rec->last_known_good_target == (lq_u8_t)LIUQIN_BOOT_TARGET_MACOS &&
            lkg_slot != failing_slot &&
            (rec->slot_health_mask & lkg_bit) != 0u) {
            /* Automatic slot rollback to the other known-good macOS slot. */
            rec->active_slot     = lkg_slot;
            rec->boot_attempts   = 1u; /* Counts as attempt 1 on fallback slot */
            rec->fallback_reason = (lq_u8_t)LIUQIN_FALLBACK_STRIKE_SLOT_SWITCH;

            out_decision->target             = requested_target;
            out_decision->slot               = (LiuqinBootSlot)lkg_slot;
            out_decision->attempt_number     = rec->boot_attempts;
            out_decision->fallback_triggered = LQ_TRUE;
            out_decision->nvram_dirty        = LQ_TRUE;
            out_decision->fallback_reason    = LIUQIN_FALLBACK_STRIKE_SLOT_SWITCH;
            return LIUQIN_GUARD_OK;
        }

        /* No healthy alternate macOS slot remains -> escape safely to Android HyperOS 3. */
        rec->fallback_reason = (lq_u8_t)LIUQIN_FALLBACK_STRIKE_ANDROID;
        rec->flags          |= LIUQIN_BOOT_FLAG_FORCE_MENU;

        out_decision->target             = LIUQIN_BOOT_TARGET_ANDROID_HYPEROS;
        out_decision->slot               = (LiuqinBootSlot)rec->active_slot;
        out_decision->attempt_number     = rec->boot_attempts;
        out_decision->fallback_triggered = LQ_TRUE;
        out_decision->nvram_dirty        = LQ_TRUE;
        out_decision->fallback_reason    = LIUQIN_FALLBACK_STRIKE_ANDROID;
        out_decision->effective_flags    = rec->flags;
        return LIUQIN_GUARD_OK;
    }

    /* Normal guarded macOS boot: increment strike counter BEFORE jumping to XNU. */
    rec->boot_attempts++;
    rec->boot_sequence++;
    rec->fallback_reason = (requested_target == LIUQIN_BOOT_TARGET_MACOS_SAFE_MODE)
                               ? (lq_u8_t)LIUQIN_FALLBACK_USER_SAFE_MODE
                               : (lq_u8_t)LIUQIN_FALLBACK_NONE;

    out_decision->target             = requested_target;
    out_decision->slot               = (LiuqinBootSlot)rec->active_slot;
    out_decision->attempt_number     = rec->boot_attempts;
    out_decision->fallback_triggered = LQ_FALSE;
    out_decision->nvram_dirty        = LQ_TRUE;
    out_decision->fallback_reason    = (LiuqinFallbackReason)rec->fallback_reason;
    return LIUQIN_GUARD_OK;
}

/* Called by macOS kernel/userspace once boot reaches healthy desktop/launchd. */
static inline LiuqinGuardStatus liuqin_boot_guard_commit_boot_success(LiuqinBootGuardRecord *rec)
{
    if (!rec) {
        return LIUQIN_GUARD_ERR_NULL;
    }
    const LiuqinGuardStatus st = liuqin_boot_guard_validate_fields(rec);
    if (st != LIUQIN_GUARD_OK) {
        return st;
    }

    rec->boot_attempts          = 0u;
    rec->last_known_good_target = (lq_u8_t)LIUQIN_BOOT_TARGET_MACOS;
    rec->last_known_good_slot   = rec->active_slot;
    rec->slot_health_mask      |= (lq_u8_t)(1u << rec->active_slot);
    rec->fallback_reason        = (lq_u8_t)LIUQIN_FALLBACK_NONE;
    rec->flags                 &= ~LIUQIN_BOOT_FLAG_FORCE_MENU;
    rec->boot_sequence++;
    return LIUQIN_GUARD_OK;
}

/* Stage an OTA/overlay update onto the inactive slot while keeping LKG intact. */
static inline LiuqinGuardStatus liuqin_boot_guard_stage_update_slot(LiuqinBootGuardRecord *rec,
                                                                    const lq_u8_t new_boot_bin_sha256[32])
{
    if (!rec || !new_boot_bin_sha256) {
        return LIUQIN_GUARD_ERR_NULL;
    }
    const LiuqinGuardStatus st = liuqin_boot_guard_validate_fields(rec);
    if (st != LIUQIN_GUARD_OK) {
        return st;
    }

    const lq_u8_t next_slot = (rec->active_slot == (lq_u8_t)LIUQIN_BOOT_SLOT_A)
                                  ? (lq_u8_t)LIUQIN_BOOT_SLOT_B
                                  : (lq_u8_t)LIUQIN_BOOT_SLOT_A;
    rec->active_slot      = next_slot;
    rec->boot_attempts    = 0u;
    rec->fallback_reason  = (lq_u8_t)LIUQIN_FALLBACK_NONE;
    rec->slot_health_mask &= (lq_u8_t)(~(1u << next_slot)); /* Unproven until commit */
    lq_bg_memcpy(rec->boot_bin_sha256, new_boot_bin_sha256, 32u);
    rec->boot_sequence++;
    return LIUQIN_GUARD_OK;
}

/* -------------------------------------------------------------------------
 * BOOT.BIN read-only overlay header builder & verifier
 * ------------------------------------------------------------------------- */

static inline LiuqinGuardStatus liuqin_boot_bin_build_header(const lq_u8_t *payload,
                                                             lq_size_t payload_size,
                                                             lq_u32_t flags,
                                                             lq_u8_t out_header[LIUQIN_BOOT_BIN_HEADER_BYTES])
{
    if (!payload || !out_header) {
        return LIUQIN_GUARD_ERR_NULL;
    }
    if (payload_size == 0u || payload_size > LIUQIN_BOOT_BIN_MAX_PAYLOAD) {
        return LIUQIN_GUARD_ERR_BAD_SIZE;
    }

    lq_u8_t digest[32];
    liuqin_sha256(payload, payload_size, digest);

    lq_bg_memzero(out_header, LIUQIN_BOOT_BIN_HEADER_BYTES);
    lq_bg_wr32_le(out_header + 0u,  LIUQIN_BOOT_BIN_MAGIC);
    lq_bg_wr16_le(out_header + 4u,  LIUQIN_BOOT_BIN_VERSION);
    lq_bg_wr16_le(out_header + 6u,  LIUQIN_BOOT_BIN_HEADER_BYTES);
    lq_bg_wr32_le(out_header + 8u,  flags);
    lq_bg_wr32_le(out_header + 12u, (lq_u32_t)payload_size);
    lq_bg_wr32_le(out_header + 16u, LIUQIN_BOARD_ID_EXPECTED);
    lq_bg_wr32_le(out_header + 20u, LIUQIN_SOC_ID_EXPECTED);
    lq_bg_memcpy(out_header + 24u, digest, 32u);
    lq_bg_wr32_le(out_header + 56u, 0u); /* reserved */
    const lq_u32_t hcrc = liuqin_boot_guard_crc32(out_header, LIUQIN_BOOT_BIN_HEADER_BYTES - 4u);
    lq_bg_wr32_le(out_header + 60u, hcrc);
    return LIUQIN_GUARD_OK;
}

static inline LiuqinGuardStatus liuqin_boot_bin_verify(const lq_u8_t *image,
                                                       lq_size_t image_len,
                                                       const lq_u8_t *expected_image_sha256,
                                                       LiuqinBootBinHeader *out_hdr)
{
    if (!image) {
        return LIUQIN_GUARD_ERR_NULL;
    }
    if (image_len < LIUQIN_BOOT_BIN_HEADER_BYTES) {
        return LIUQIN_GUARD_ERR_TOO_SMALL;
    }

    LiuqinBootBinHeader hdr;
    lq_bg_memzero(&hdr, sizeof(hdr));
    hdr.magic          = lq_bg_rd32_le(image + 0u);
    hdr.header_version = lq_bg_rd16_le(image + 4u);
    hdr.header_size    = lq_bg_rd16_le(image + 6u);
    hdr.flags          = lq_bg_rd32_le(image + 8u);
    hdr.payload_size   = lq_bg_rd32_le(image + 12u);
    hdr.board_id       = lq_bg_rd32_le(image + 16u);
    hdr.soc_id         = lq_bg_rd32_le(image + 20u);
    lq_bg_memcpy(hdr.payload_sha256, image + 24u, 32u);
    hdr.reserved       = lq_bg_rd32_le(image + 56u);
    hdr.header_crc32   = lq_bg_rd32_le(image + 60u);

    if (hdr.magic != LIUQIN_BOOT_BIN_MAGIC) {
        return LIUQIN_GUARD_ERR_BAD_MAGIC;
    }
    if (hdr.header_version != LIUQIN_BOOT_BIN_VERSION) {
        return LIUQIN_GUARD_ERR_BAD_VERSION;
    }
    if (hdr.header_size != LIUQIN_BOOT_BIN_HEADER_BYTES) {
        return LIUQIN_GUARD_ERR_BAD_SIZE;
    }

    const lq_u32_t calc_crc = liuqin_boot_guard_crc32(image, LIUQIN_BOOT_BIN_HEADER_BYTES - 4u);
    if (calc_crc != hdr.header_crc32) {
        return LIUQIN_GUARD_ERR_BAD_CRC;
    }
    if (hdr.board_id != LIUQIN_BOARD_ID_EXPECTED || hdr.soc_id != LIUQIN_SOC_ID_EXPECTED) {
        return LIUQIN_GUARD_ERR_BAD_BOARD;
    }
    if ((hdr.flags & LIUQIN_BOOT_BIN_FLAG_READONLY) == 0u) {
        return LIUQIN_GUARD_ERR_NOT_READONLY;
    }
    if (hdr.payload_size == 0u || hdr.payload_size > LIUQIN_BOOT_BIN_MAX_PAYLOAD) {
        return LIUQIN_GUARD_ERR_BAD_SIZE;
    }

    const lq_size_t total_needed = (lq_size_t)hdr.header_size + (lq_size_t)hdr.payload_size;
    if (total_needed < (lq_size_t)hdr.header_size || image_len < total_needed) {
        return LIUQIN_GUARD_ERR_TOO_SMALL;
    }

    lq_u8_t actual_payload_sha[32];
    liuqin_sha256(image + hdr.header_size, (lq_size_t)hdr.payload_size, actual_payload_sha);
    if (!lq_bg_ct_eq(actual_payload_sha, hdr.payload_sha256, 32u)) {
        return LIUQIN_GUARD_ERR_PAYLOAD_HASH;
    }

    if (expected_image_sha256 != NULL) {
        lq_u8_t actual_image_sha[32];
        liuqin_sha256(image, total_needed, actual_image_sha);
        if (!lq_bg_ct_eq(actual_image_sha, expected_image_sha256, 32u)) {
            return LIUQIN_GUARD_ERR_IMAGE_HASH;
        }
    }

    if (out_hdr) {
        *out_hdr = hdr;
    }
    return LIUQIN_GUARD_OK;
}

/* -------------------------------------------------------------------------
 * Stage 0 touch menu hit-tester (portrait 1800x2880 & landscape 2880x1800)
 * and volume-key navigation state machine
 * ------------------------------------------------------------------------- */

static inline const char *liuqin_boot_target_title(LiuqinBootTarget target)
{
    switch (target) {
    case LIUQIN_BOOT_TARGET_MACOS:
        return "macOS 27.3";
    case LIUQIN_BOOT_TARGET_ANDROID_HYPEROS:
        return "Android HyperOS 3";
    case LIUQIN_BOOT_TARGET_MACOS_SAFE_MODE:
        return "macOS Safe Mode";
    case LIUQIN_BOOT_TARGET_UEFI_RECOVERY:
        return "UEFI Shell / Recovery";
    default:
        return "Unknown";
    }
}

static inline LiuqinGuardStatus liuqin_stage0_compute_layout(lq_u32_t screen_w,
                                                             lq_u32_t screen_h,
                                                             LiuqinStage0Layout *out_layout)
{
    if (!out_layout) {
        return LIUQIN_GUARD_ERR_NULL;
    }
    if (screen_w < 640u || screen_h < 480u) {
        return LIUQIN_GUARD_ERR_BAD_SIZE;
    }

    lq_bg_memzero(out_layout, sizeof(*out_layout));
    out_layout->screen_width  = screen_w;
    out_layout->screen_height = screen_h;
    out_layout->is_landscape  = (screen_w > screen_h) ? LQ_TRUE : LQ_FALSE;

    const LiuqinBootTarget targets[LIUQIN_STAGE0_TARGET_COUNT] = {
        LIUQIN_BOOT_TARGET_MACOS,
        LIUQIN_BOOT_TARGET_ANDROID_HYPEROS,
        LIUQIN_BOOT_TARGET_MACOS_SAFE_MODE,
        LIUQIN_BOOT_TARGET_UEFI_RECOVERY
    };

    if (!out_layout->is_landscape) {
        /* Portrait (native 1800x2880 UEFI GOP): 4 vertically stacked full-width touch cards */
        const lq_u32_t margin_x = screen_w / 10u;          /* 180 px @ 1800 */
        const lq_u32_t card_w   = screen_w - 2u * margin_x;/* 1440 px @ 1800 */
        const lq_u32_t top_y    = (screen_h * 2u) / 9u;    /* 640 px @ 2880 */
        const lq_u32_t card_h   = screen_h / 8u;           /* 360 px @ 2880 */
        const lq_u32_t gap_y    = screen_h / 36u;          /* 80 px @ 2880 */

        for (lq_u32_t i = 0u; i < LIUQIN_STAGE0_TARGET_COUNT; ++i) {
            out_layout->buttons[i].x      = margin_x;
            out_layout->buttons[i].y      = top_y + i * (card_h + gap_y);
            out_layout->buttons[i].width  = card_w;
            out_layout->buttons[i].height = card_h;
            out_layout->buttons[i].target = targets[i];
            out_layout->buttons[i].title  = liuqin_boot_target_title(targets[i]);
        }
    } else {
        /* Landscape (2880x1800): 2x2 grid of wide touch cards */
        const lq_u32_t margin_x = (screen_w * 11u) / 144u; /* 220 px @ 2880 */
        const lq_u32_t gap_x    = screen_w / 18u;          /* 160 px @ 2880 */
        const lq_u32_t card_w   = (screen_w - 2u * margin_x - gap_x) / 2u; /* 1140 px */
        const lq_u32_t top_y    = (screen_h * 7u) / 30u;   /* 420 px @ 1800 */
        const lq_u32_t gap_y    = screen_h / 18u;          /* 100 px @ 1800 */
        const lq_u32_t card_h   = (screen_h * 4u) / 15u;   /* 480 px @ 1800 */

        for (lq_u32_t i = 0u; i < LIUQIN_STAGE0_TARGET_COUNT; ++i) {
            const lq_u32_t col = i & 1u;
            const lq_u32_t row = i >> 1u;
            out_layout->buttons[i].x      = margin_x + col * (card_w + gap_x);
            out_layout->buttons[i].y      = top_y + row * (card_h + gap_y);
            out_layout->buttons[i].width  = card_w;
            out_layout->buttons[i].height = card_h;
            out_layout->buttons[i].target = targets[i];
            out_layout->buttons[i].title  = liuqin_boot_target_title(targets[i]);
        }
    }

    return LIUQIN_GUARD_OK;
}

static inline lq_bool_t liuqin_stage0_hit_test(const LiuqinStage0Layout *layout,
                                               lq_u32_t touch_x,
                                               lq_u32_t touch_y,
                                               LiuqinBootTarget *out_target)
{
    if (!layout || touch_x >= layout->screen_width || touch_y >= layout->screen_height) {
        return LQ_FALSE;
    }

    for (lq_u32_t i = 0u; i < LIUQIN_STAGE0_TARGET_COUNT; ++i) {
        const LiuqinTouchRect *r = &layout->buttons[i];
        if (touch_x >= r->x && touch_x < (r->x + r->width) &&
            touch_y >= r->y && touch_y < (r->y + r->height)) {
            if (out_target) {
                *out_target = r->target;
            }
            return LQ_TRUE;
        }
    }
    return LQ_FALSE;
}

static inline void liuqin_stage0_menu_init(LiuqinStage0MenuState *menu,
                                           LiuqinBootTarget default_target,
                                           lq_u32_t timeout_ms,
                                           lq_bool_t force_pause)
{
    if (!menu) {
        return;
    }
    lq_bg_memzero(menu, sizeof(*menu));
    const lq_u32_t idx = lq_valid_target((lq_u8_t)default_target) ? (lq_u32_t)default_target : 0u;
    menu->selected_index   = idx;
    menu->selected_target  = (LiuqinBootTarget)idx;
    menu->remaining_ms     = timeout_ms;
    menu->countdown_paused = (force_pause || timeout_ms == 0u) ? LQ_TRUE : LQ_FALSE;
    menu->confirmed        = LQ_FALSE;
    menu->touched_once     = LQ_FALSE;
}

static inline lq_bool_t liuqin_stage0_menu_handle_key(LiuqinStage0MenuState *menu,
                                                      LiuqinStage0Key key)
{
    if (!menu || menu->confirmed) {
        return menu ? menu->confirmed : LQ_FALSE;
    }

    switch (key) {
    case LIUQIN_KEY_VOL_UP:
        menu->countdown_paused = LQ_TRUE;
        menu->selected_index   = (menu->selected_index + LIUQIN_STAGE0_TARGET_COUNT - 1u) %
                                 LIUQIN_STAGE0_TARGET_COUNT;
        menu->selected_target  = (LiuqinBootTarget)menu->selected_index;
        break;
    case LIUQIN_KEY_VOL_DOWN:
        menu->countdown_paused = LQ_TRUE;
        menu->selected_index   = (menu->selected_index + 1u) % LIUQIN_STAGE0_TARGET_COUNT;
        menu->selected_target  = (LiuqinBootTarget)menu->selected_index;
        break;
    case LIUQIN_KEY_POWER_CONFIRM:
        menu->countdown_paused = LQ_TRUE;
        menu->confirmed        = LQ_TRUE;
        break;
    case LIUQIN_KEY_ESC_PAUSE:
        menu->countdown_paused = LQ_TRUE;
        break;
    case LIUQIN_KEY_NONE:
    default:
        break;
    }
    return menu->confirmed;
}

static inline lq_bool_t liuqin_stage0_menu_handle_touch(LiuqinStage0MenuState *menu,
                                                        const LiuqinStage0Layout *layout,
                                                        lq_u32_t touch_x,
                                                        lq_u32_t touch_y,
                                                        lq_bool_t require_confirm_tap)
{
    if (!menu || !layout || menu->confirmed) {
        return menu ? menu->confirmed : LQ_FALSE;
    }

    LiuqinBootTarget hit = LIUQIN_BOOT_TARGET_MACOS;
    if (!liuqin_stage0_hit_test(layout, touch_x, touch_y, &hit)) {
        /* Background tap pauses autoboot countdown safely without accidental boot */
        menu->countdown_paused = LQ_TRUE;
        return LQ_FALSE;
    }

    menu->countdown_paused = LQ_TRUE;
    if (!require_confirm_tap || (menu->touched_once && menu->selected_target == hit)) {
        menu->selected_index  = (lq_u32_t)hit;
        menu->selected_target = hit;
        menu->confirmed       = LQ_TRUE;
    } else {
        menu->selected_index  = (lq_u32_t)hit;
        menu->selected_target = hit;
        menu->touched_once    = LQ_TRUE;
    }
    return menu->confirmed;
}

static inline lq_bool_t liuqin_stage0_menu_tick(LiuqinStage0MenuState *menu,
                                                lq_u32_t delta_ms)
{
    if (!menu || menu->confirmed || menu->countdown_paused) {
        return menu ? menu->confirmed : LQ_FALSE;
    }
    if (delta_ms >= menu->remaining_ms) {
        menu->remaining_ms = 0u;
        menu->confirmed    = LQ_TRUE;
    } else {
        menu->remaining_ms -= delta_ms;
    }
    return menu->confirmed;
}

#ifdef __cplusplus
}
#endif

#endif /* LIUQIN_BOOT_GUARD_H */
