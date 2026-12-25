/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Xiaomi Pad 6 Pro (liuqin, Qualcomm SM8475 / Snapdragon 8+ Gen 1)
 * Phase 5 Deterministic Hardware-Bound Platform Identity (Mac17,11) &
 * Persistent AppleAuthStore Dual-Copy A/B NVRAM Record ('LQAS').
 *
 * Pure ISO C11, zero dynamic allocation, zero floating point, zero external deps.
 */

#include "LiuqinAuthIdentity.h"

#include <string.h>

_Static_assert(
    LIUQIN_AUTH_STORE_HEADER_BYTES +
        (LIUQIN_AUTH_STORE_SLOT_COUNT * LIUQIN_AUTH_STORE_SLOT_WIRE_BYTES) +
        LIUQIN_AUTH_STORE_RESERVED_BYTES + 4u == LIUQIN_AUTH_STORE_RECORD_BYTES,
    "AppleAuthStore LQAS wire layout must be exactly 512 bytes"
);

_Static_assert(
    sizeof(LIUQIN_AUTH_SAFE_ALPHABET) - 1u == LIUQIN_AUTH_SAFE_ALPHABET_LEN,
    "Apple-safe serial alphabet must be exactly 32 characters"
);

/* -------------------------------------------------------------------------
 * Freestanding Byte, Endian & Constant-Time Helpers
 * ------------------------------------------------------------------------- */

static void secure_memzero(void *dst, size_t len)
{
    volatile uint8_t *p = (volatile uint8_t *)dst;
    for (size_t i = 0u; i < len; ++i) {
        p[i] = 0u;
    }
}

static bool ct_equal(const uint8_t *a, const uint8_t *b, size_t len)
{
    uint8_t diff = 0u;
    for (size_t i = 0u; i < len; ++i) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return diff == 0u;
}

static uint16_t rd16_le(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8u));
}

static uint32_t rd32_le(const uint8_t *p)
{
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8u) |
           ((uint32_t)p[2] << 16u) |
           ((uint32_t)p[3] << 24u);
}

static uint64_t rd64_le(const uint8_t *p)
{
    return ((uint64_t)rd32_le(p)) | (((uint64_t)rd32_le(p + 4u)) << 32u);
}

static void wr16_le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8u) & 0xFFu);
}

static void wr32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8u) & 0xFFu);
    p[2] = (uint8_t)((v >> 16u) & 0xFFu);
    p[3] = (uint8_t)((v >> 24u) & 0xFFu);
}

static void wr64_le(uint8_t *p, uint64_t v)
{
    wr32_le(p, (uint32_t)(v & 0xFFFFFFFFULL));
    wr32_le(p + 4u, (uint32_t)((v >> 32u) & 0xFFFFFFFFULL));
}

static uint32_t rd32_be(const uint8_t *p)
{
    return (((uint32_t)p[0]) << 24u) |
           (((uint32_t)p[1]) << 16u) |
           (((uint32_t)p[2]) << 8u)  |
           ((uint32_t)p[3]);
}

static void wr32_be(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 24u) & 0xFFu);
    p[1] = (uint8_t)((v >> 16u) & 0xFFu);
    p[2] = (uint8_t)((v >> 8u) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

/* -------------------------------------------------------------------------
 * Self-Contained FIPS 180-4 SHA-256 & IEEE 802.3 CRC-32
 * ------------------------------------------------------------------------- */

static uint32_t sha_rotr(uint32_t x, uint32_t n)
{
    return (x >> n) | (x << (32u - n));
}

static void sha256_compress(uint32_t state[8], const uint8_t block[64])
{
    static const uint32_t k[64] = {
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

    uint32_t w[64];
    for (uint32_t i = 0u; i < 16u; ++i) {
        w[i] = rd32_be(block + (i * 4u));
    }
    for (uint32_t i = 16u; i < 64u; ++i) {
        const uint32_t s0 = sha_rotr(w[i - 15u], 7u) ^ sha_rotr(w[i - 15u], 18u) ^ (w[i - 15u] >> 3u);
        const uint32_t s1 = sha_rotr(w[i - 2u], 17u) ^ sha_rotr(w[i - 2u], 19u) ^ (w[i - 2u] >> 10u);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }

    uint32_t a = state[0];
    uint32_t b = state[1];
    uint32_t c = state[2];
    uint32_t d = state[3];
    uint32_t e = state[4];
    uint32_t f = state[5];
    uint32_t g = state[6];
    uint32_t h = state[7];

    for (uint32_t i = 0u; i < 64u; ++i) {
        const uint32_t S1  = sha_rotr(e, 6u) ^ sha_rotr(e, 11u) ^ sha_rotr(e, 25u);
        const uint32_t ch  = (e & f) ^ ((~e) & g);
        const uint32_t t1  = h + S1 + ch + k[i] + w[i];
        const uint32_t S0  = sha_rotr(a, 2u) ^ sha_rotr(a, 13u) ^ sha_rotr(a, 22u);
        const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t t2  = S0 + maj;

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

    secure_memzero(w, sizeof(w));
}

void liuqin_auth_sha256_init(LiuqinAuthSha256Ctx *ctx)
{
    if (!ctx) {
        return;
    }
    ctx->state[0]    = 0x6A09E667u;
    ctx->state[1]    = 0xBB67AE85u;
    ctx->state[2]    = 0x3C6EF372u;
    ctx->state[3]    = 0xA54FF53Au;
    ctx->state[4]    = 0x510E527Fu;
    ctx->state[5]    = 0x9B05688Cu;
    ctx->state[6]    = 0x1F83D9ABu;
    ctx->state[7]    = 0x5BE0CD19u;
    ctx->total_bytes = 0ULL;
    ctx->buf_len     = 0u;
    memset(ctx->buf, 0, sizeof(ctx->buf));
}

void liuqin_auth_sha256_update(LiuqinAuthSha256Ctx *ctx, const uint8_t *data, size_t len)
{
    if (!ctx || (!data && len > 0u)) {
        return;
    }
    ctx->total_bytes += (uint64_t)len;
    size_t off = 0u;

    if (ctx->buf_len > 0u) {
        const size_t need = 64u - (size_t)ctx->buf_len;
        const size_t take = (len < need) ? len : need;
        memcpy(ctx->buf + ctx->buf_len, data, take);
        ctx->buf_len += (uint32_t)take;
        off += take;
        if (ctx->buf_len == 64u) {
            sha256_compress(ctx->state, ctx->buf);
            ctx->buf_len = 0u;
        }
    }

    while (off + 64u <= len) {
        sha256_compress(ctx->state, data + off);
        off += 64u;
    }

    if (off < len) {
        const size_t rem = len - off;
        memcpy(ctx->buf, data + off, rem);
        ctx->buf_len = (uint32_t)rem;
    }
}

void liuqin_auth_sha256_final(LiuqinAuthSha256Ctx *ctx, uint8_t out[32])
{
    if (!ctx || !out) {
        return;
    }
    const uint64_t total_bits = ctx->total_bytes * 8ULL;
    ctx->buf[ctx->buf_len++] = 0x80u;
    if (ctx->buf_len > 56u) {
        while (ctx->buf_len < 64u) {
            ctx->buf[ctx->buf_len++] = 0u;
        }
        sha256_compress(ctx->state, ctx->buf);
        ctx->buf_len = 0u;
    }
    while (ctx->buf_len < 56u) {
        ctx->buf[ctx->buf_len++] = 0u;
    }
    wr32_be(ctx->buf + 56u, (uint32_t)((total_bits >> 32u) & 0xFFFFFFFFULL));
    wr32_be(ctx->buf + 60u, (uint32_t)(total_bits & 0xFFFFFFFFULL));
    sha256_compress(ctx->state, ctx->buf);

    for (uint32_t i = 0u; i < 8u; ++i) {
        wr32_be(out + (i * 4u), ctx->state[i]);
    }
    secure_memzero(ctx, sizeof(*ctx));
}

void liuqin_auth_sha256(const uint8_t *data, size_t len, uint8_t out[32])
{
    if (!out) {
        return;
    }
    LiuqinAuthSha256Ctx ctx;
    liuqin_auth_sha256_init(&ctx);
    liuqin_auth_sha256_update(&ctx, data, len);
    liuqin_auth_sha256_final(&ctx, out);
}

uint32_t liuqin_auth_crc32(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    if (!data && len > 0u) {
        return 0u;
    }
    for (size_t i = 0u; i < len; ++i) {
        crc ^= (uint32_t)data[i];
        for (uint32_t bit = 0u; bit < 8u; ++bit) {
            const uint32_t mask = (uint32_t)(0u - (crc & 1u));
            crc = (crc >> 1u) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

/* -------------------------------------------------------------------------
 * Persistent wlan_mac.bin Parser & Format Validators
 * ------------------------------------------------------------------------- */

static int hex_nibble(uint8_t c)
{
    if (c >= '0' && c <= '9') return (int)(c - '0');
    if (c >= 'a' && c <= 'f') return (int)(c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return (int)(c - 'A' + 10);
    return -1;
}

static char upper_hex_char(uint8_t nibble)
{
    static const char kHex[16] = "0123456789ABCDEF";
    return kHex[nibble & 0x0Fu];
}

bool liuqin_auth_mac_valid(const uint8_t mac[6])
{
    if (!mac) {
        return false;
    }
    uint8_t or_all = 0u;
    uint8_t and_all = 0xFFu;
    for (unsigned i = 0u; i < 6u; ++i) {
        or_all  |= mac[i];
        and_all &= mac[i];
    }
    if (or_all == 0u || and_all == 0xFFu) {
        return false;
    }
    /* Reject multicast addresses (bit 0 of MSB byte must be 0 = unicast). */
    if ((mac[0] & 0x01u) != 0u) {
        return false;
    }
    return true;
}

bool liuqin_auth_parse_wlan_mac(const uint8_t *blob, size_t len, uint8_t out_mac[6])
{
    if (!blob || !out_mac || len < 6u) {
        return false;
    }
    if (len == 6u) {
        if (!liuqin_auth_mac_valid(blob)) {
            return false;
        }
        memcpy(out_mac, blob, 6u);
        return true;
    }

    size_t start = 0u;
    for (size_t i = 0u; i < len; ++i) {
        if (blob[i] == '=') {
            start = i + 1u;
            break;
        }
    }

    uint8_t parsed[6] = { 0u };
    unsigned nibbles = 0u;
    for (size_t i = start; i < len && nibbles < 12u; ++i) {
        const uint8_t ch = blob[i];
        if (ch == ':' || ch == '-' || ch == ' ' || ch == '\t') {
            continue;
        }
        const int v = hex_nibble(ch);
        if (v < 0) {
            if (nibbles > 0u) {
                break;
            }
            continue;
        }
        parsed[nibbles / 2u] = (uint8_t)((nibbles & 1u)
                                             ? ((parsed[nibbles / 2u] << 4u) | (uint8_t)v)
                                             : (uint8_t)v);
        nibbles++;
    }
    if (nibbles != 12u || !liuqin_auth_mac_valid(parsed)) {
        return false;
    }
    memcpy(out_mac, parsed, 6u);
    return true;
}

static bool is_safe_alnum_char(char c)
{
    if (c >= '0' && c <= '9') {
        return true;
    }
    if (c >= 'A' && c <= 'Z') {
        return c != 'I' && c != 'O' && c != 'Q' && c != 'U';
    }
    return false;
}

bool liuqin_auth_is_valid_serial(const char *serial)
{
    if (!serial) {
        return false;
    }
    for (size_t i = 0u; i < LIUQIN_AUTH_SERIAL_LEN; ++i) {
        if (!is_safe_alnum_char(serial[i])) {
            return false;
        }
    }
    return serial[LIUQIN_AUTH_SERIAL_LEN] == '\0';
}

bool liuqin_auth_is_valid_mlb(const char *mlb)
{
    if (!mlb) {
        return false;
    }
    for (size_t i = 0u; i < LIUQIN_AUTH_MLB_LEN; ++i) {
        if (!is_safe_alnum_char(mlb[i])) {
            return false;
        }
    }
    return mlb[LIUQIN_AUTH_MLB_LEN] == '\0';
}

bool liuqin_auth_is_valid_uuid_v5(const char *uuid_str)
{
    if (!uuid_str) {
        return false;
    }
    for (size_t i = 0u; i < LIUQIN_AUTH_UUID_STR_LEN; ++i) {
        const char c = uuid_str[i];
        if (i == 8u || i == 13u || i == 18u || i == 23u) {
            if (c != '-') {
                return false;
            }
        } else {
            if (hex_nibble((uint8_t)c) < 0) {
                return false;
            }
        }
    }
    if (uuid_str[LIUQIN_AUTH_UUID_STR_LEN] != '\0') {
        return false;
    }
    /* RFC 4122 Version 5: xxxxxxxx-xxxx-5xxx-yxxx-xxxxxxxxxxxx */
    if (uuid_str[14] != '5') {
        return false;
    }
    /* RFC 4122 Variant 1 (10xx): y in {8, 9, A, B, a, b} */
    const int var_nib = hex_nibble((uint8_t)uuid_str[19]);
    return var_nib >= 8 && var_nib <= 11;
}

/* -------------------------------------------------------------------------
 * Deterministic Hardware-Bound Platform Identity Derivation (Mac17,11)
 * ------------------------------------------------------------------------- */

static bool entropy_bytes_nondegenerate(const uint8_t *buf, size_t len)
{
    if (!buf || len < LIUQIN_AUTH_MIN_CHIP_ID_BYTES || len > LIUQIN_AUTH_MAX_CHIP_ID_BYTES) {
        return false;
    }
    uint8_t or_all  = 0u;
    uint8_t and_all = 0xFFu;
    for (size_t i = 0u; i < len; ++i) {
        or_all  |= buf[i];
        and_all &= buf[i];
    }
    return or_all != 0u && and_all != 0xFFu;
}

static void sha256_update_u32_le(LiuqinAuthSha256Ctx *ctx, uint32_t v)
{
    uint8_t tmp[4];
    wr32_le(tmp, v);
    liuqin_auth_sha256_update(ctx, tmp, 4u);
}

static void derive_domain_digest(const char *domain,
                                 const uint8_t *prefix_opt,
                                 size_t prefix_len,
                                 const uint8_t *chip_id,
                                 size_t chip_id_len,
                                 bool has_wlan_mac,
                                 const uint8_t wlan_mac[6],
                                 uint8_t out[32])
{
    LiuqinAuthSha256Ctx ctx;
    liuqin_auth_sha256_init(&ctx);

    if (prefix_opt && prefix_len > 0u) {
        liuqin_auth_sha256_update(&ctx, prefix_opt, prefix_len);
    }

    const size_t dom_len = strlen(domain);
    sha256_update_u32_le(&ctx, (uint32_t)dom_len);
    liuqin_auth_sha256_update(&ctx, (const uint8_t *)domain, dom_len);

    sha256_update_u32_le(&ctx, LIUQIN_AUTH_BOARD_ID);
    sha256_update_u32_le(&ctx, LIUQIN_AUTH_SOC_ID);

    sha256_update_u32_le(&ctx, (uint32_t)chip_id_len);
    liuqin_auth_sha256_update(&ctx, chip_id, chip_id_len);

    const uint8_t mac_tag = has_wlan_mac ? 1u : 0u;
    liuqin_auth_sha256_update(&ctx, &mac_tag, 1u);
    if (has_wlan_mac) {
        liuqin_auth_sha256_update(&ctx, wlan_mac, 6u);
    }

    liuqin_auth_sha256_final(&ctx, out);
}

static void format_uuid_string(const uint8_t u[16], char out[37])
{
    size_t pos = 0u;
    for (unsigned i = 0u; i < 16u; ++i) {
        if (i == 4u || i == 6u || i == 8u || i == 10u) {
            out[pos++] = '-';
        }
        out[pos++] = upper_hex_char((uint8_t)(u[i] >> 4u));
        out[pos++] = upper_hex_char((uint8_t)(u[i] & 0x0Fu));
    }
    out[pos] = '\0';
}

static void compute_identity_binding(const LiuqinAuthIdentity *id,
                                     uint8_t out_binding[LIUQIN_AUTH_BINDING_LEN])
{
    static const char kBindDomain[] = "liuqin:Mac17,11:auth-binding:v1";
    LiuqinAuthSha256Ctx ctx;
    liuqin_auth_sha256_init(&ctx);
    liuqin_auth_sha256_update(&ctx, (const uint8_t *)kBindDomain, sizeof(kBindDomain) - 1u);
    liuqin_auth_sha256_update(&ctx, (const uint8_t *)id->serial, LIUQIN_AUTH_SERIAL_LEN);
    liuqin_auth_sha256_update(&ctx, (const uint8_t *)id->mlb, LIUQIN_AUTH_MLB_LEN);
    liuqin_auth_sha256_update(&ctx, id->rom, LIUQIN_AUTH_ROM_LEN);
    liuqin_auth_sha256_update(&ctx, id->uuid_bytes, LIUQIN_AUTH_UUID_BYTES);

    uint8_t digest[32];
    liuqin_auth_sha256_final(&ctx, digest);
    memcpy(out_binding, digest, LIUQIN_AUTH_BINDING_LEN);
    secure_memzero(digest, sizeof(digest));
}

LiuqinAuthStatus liuqin_auth_derive_identity(const LiuqinAuthEntropy *entropy,
                                             LiuqinAuthIdentity *out_id)
{
    if (!entropy || !out_id) {
        return LIUQIN_AUTH_ERR_NULL;
    }
    memset(out_id, 0, sizeof(*out_id));

    if (!entropy_bytes_nondegenerate(entropy->unique_chip_id, entropy->unique_chip_id_len)) {
        return LIUQIN_AUTH_ERR_BAD_ENTROPY;
    }

    uint8_t parsed_wlan_mac[6] = { 0u };
    bool has_wlan_mac = false;
    if (entropy->wlan_mac_blob != NULL && entropy->wlan_mac_blob_len > 0u) {
        if (!liuqin_auth_parse_wlan_mac(entropy->wlan_mac_blob,
                                        entropy->wlan_mac_blob_len,
                                        parsed_wlan_mac)) {
            return LIUQIN_AUTH_ERR_BAD_MAC;
        }
        has_wlan_mac = true;
    } else if (entropy->wlan_mac_blob == NULL && entropy->wlan_mac_blob_len > 0u) {
        return LIUQIN_AUTH_ERR_NULL;
    }

    static const char kAlpha[] = LIUQIN_AUTH_SAFE_ALPHABET;
    uint8_t digest[32];

    LiuqinAuthIdentity tmp;
    memset(&tmp, 0, sizeof(tmp));
    memcpy(tmp.mac_model, LIUQIN_AUTH_MAC_MODEL, sizeof(LIUQIN_AUTH_MAC_MODEL));
    memcpy(tmp.target_type, LIUQIN_AUTH_TARGET_TYPE, sizeof(LIUQIN_AUTH_TARGET_TYPE));

    /* 1. 12-char Apple-safe alphanumeric Serial Number (base-34 subset, no I/O/Q/U). */
    derive_domain_digest("liuqin:Mac17,11:serial:v1",
                         NULL, 0u,
                         entropy->unique_chip_id, entropy->unique_chip_id_len,
                         has_wlan_mac, parsed_wlan_mac,
                         digest);
    for (size_t i = 0u; i < LIUQIN_AUTH_SERIAL_LEN; ++i) {
        tmp.serial[i] = kAlpha[digest[i] & 0x1Fu];
    }
    tmp.serial[LIUQIN_AUTH_SERIAL_LEN] = '\0';

    /* 2. 17-char MLB (Main Logic Board serial, same Apple-safe alphabet). */
    derive_domain_digest("liuqin:Mac17,11:mlb:v1",
                         NULL, 0u,
                         entropy->unique_chip_id, entropy->unique_chip_id_len,
                         has_wlan_mac, parsed_wlan_mac,
                         digest);
    for (size_t i = 0u; i < LIUQIN_AUTH_MLB_LEN; ++i) {
        tmp.mlb[i] = kAlpha[digest[i] & 0x1Fu];
    }
    tmp.mlb[LIUQIN_AUTH_MLB_LEN] = '\0';

    /* 3. 6-byte ROM (persistent wlan_mac.bin if available, else unique-chip-id derived). */
    if (has_wlan_mac) {
        memcpy(tmp.rom, parsed_wlan_mac, LIUQIN_AUTH_ROM_LEN);
        tmp.rom_from_wlan_mac = true;
    } else {
        derive_domain_digest("liuqin:Mac17,11:rom:v1",
                             NULL, 0u,
                             entropy->unique_chip_id, entropy->unique_chip_id_len,
                             false, parsed_wlan_mac,
                             digest);
        memcpy(tmp.rom, digest, LIUQIN_AUTH_ROM_LEN);
        /* Enforce unicast (bit 0 = 0) and locally administered (bit 1 = 1). */
        tmp.rom[0] = (uint8_t)((tmp.rom[0] & 0xFEu) | 0x02u);
        if (!liuqin_auth_mac_valid(tmp.rom)) {
            tmp.rom[5] ^= 0x5Au;
        }
        tmp.rom_from_wlan_mac = false;
    }
    for (unsigned i = 0u; i < LIUQIN_AUTH_ROM_LEN; ++i) {
        tmp.rom_hex[i * 2u]      = upper_hex_char((uint8_t)(tmp.rom[i] >> 4u));
        tmp.rom_hex[i * 2u + 1u] = upper_hex_char((uint8_t)(tmp.rom[i] & 0x0Fu));
    }
    tmp.rom_hex[LIUQIN_AUTH_ROM_LEN * 2u] = '\0';

    /* 4. RFC 4122 Version-5 Platform UUID (fixed liuqin Mac17,11 namespace + SHA-256). */
    static const uint8_t kLiuqinUuidNamespace[16] = {
        0x55u, 0x6Eu, 0x69u, 0x58u, 0x4Eu, 0x55u, 0x50u, 0x6Cu,
        0x81u, 0x71u, 0x4Cu, 0x49u, 0x55u, 0x51u, 0x49u, 0x4Eu
    };
    derive_domain_digest("liuqin:Mac17,11:uuid:v1",
                         kLiuqinUuidNamespace, sizeof(kLiuqinUuidNamespace),
                         entropy->unique_chip_id, entropy->unique_chip_id_len,
                         has_wlan_mac, parsed_wlan_mac,
                         digest);
    memcpy(tmp.uuid_bytes, digest, LIUQIN_AUTH_UUID_BYTES);
    /* Set RFC 4122 Version 5 (0101xxxx) and Variant 1 (10xxxxxx). */
    tmp.uuid_bytes[6] = (uint8_t)((tmp.uuid_bytes[6] & 0x0Fu) | 0x50u);
    tmp.uuid_bytes[8] = (uint8_t)((tmp.uuid_bytes[8] & 0x3Fu) | 0x80u);
    format_uuid_string(tmp.uuid_bytes, tmp.uuid_str);

    /* 5. Compute compact hardware identity binding tag for AppleAuthStore records. */
    compute_identity_binding(&tmp, tmp.identity_binding);
    tmp.valid = true;

    secure_memzero(digest, sizeof(digest));
    *out_id = tmp;
    return LIUQIN_AUTH_OK;
}

/* -------------------------------------------------------------------------
 * Persistent AppleAuthStore NVRAM Record ('LQAS', 512 bytes, A/B dual-copy)
 * ------------------------------------------------------------------------- */

static bool valid_slot_id(LiuqinAuthSlotId slot)
{
    return (uint32_t)slot < LIUQIN_AUTH_STORE_SLOT_COUNT;
}

LiuqinAuthStatus liuqin_auth_store_init(LiuqinAuthStoreRecord *rec,
                                        const LiuqinAuthIdentity *identity_opt)
{
    if (!rec) {
        return LIUQIN_AUTH_ERR_NULL;
    }
    memset(rec, 0, sizeof(*rec));
    rec->magic       = LIUQIN_AUTH_STORE_MAGIC;
    rec->version     = LIUQIN_AUTH_STORE_VERSION;
    rec->record_size = LIUQIN_AUTH_STORE_RECORD_BYTES;
    rec->sequence    = 1ULL;
    rec->flags       = 0u;
    rec->board_id    = LIUQIN_AUTH_BOARD_ID;
    rec->soc_id      = LIUQIN_AUTH_SOC_ID;
    rec->slot_bitmap = 0u;

    if (identity_opt) {
        if (!identity_opt->valid) {
            return LIUQIN_AUTH_ERR_INVALID_ARG;
        }
        memcpy(rec->identity_binding, identity_opt->identity_binding, LIUQIN_AUTH_BINDING_LEN);
        rec->flags |= LIUQIN_AUTH_REC_FLAG_IDENTITY_BOUND;
    }
    return LIUQIN_AUTH_OK;
}

LiuqinAuthStatus liuqin_auth_store_validate(const LiuqinAuthStoreRecord *rec)
{
    if (!rec) {
        return LIUQIN_AUTH_ERR_NULL;
    }
    if (rec->magic != LIUQIN_AUTH_STORE_MAGIC) {
        return LIUQIN_AUTH_ERR_BAD_MAGIC;
    }
    if (rec->version != LIUQIN_AUTH_STORE_VERSION) {
        return LIUQIN_AUTH_ERR_BAD_VERSION;
    }
    if (rec->record_size != LIUQIN_AUTH_STORE_RECORD_BYTES) {
        return LIUQIN_AUTH_ERR_BAD_SIZE;
    }
    if (rec->board_id != LIUQIN_AUTH_BOARD_ID || rec->soc_id != LIUQIN_AUTH_SOC_ID) {
        return LIUQIN_AUTH_ERR_BAD_BOARD;
    }
    if (rec->sequence == 0ULL || (rec->flags & ~LIUQIN_AUTH_REC_FLAG_KNOWN_MASK) != 0u) {
        return LIUQIN_AUTH_ERR_BAD_FIELD;
    }
    const uint32_t valid_bitmap_mask = (1u << LIUQIN_AUTH_STORE_SLOT_COUNT) - 1u;
    if ((rec->slot_bitmap & ~valid_bitmap_mask) != 0u) {
        return LIUQIN_AUTH_ERR_BAD_FIELD;
    }

    for (uint32_t i = 0u; i < LIUQIN_AUTH_STORE_SLOT_COUNT; ++i) {
        const LiuqinAuthSlot *s = &rec->slots[i];
        const bool bit_set = ((rec->slot_bitmap & (1u << i)) != 0u);
        if (s->data_len > LIUQIN_AUTH_STORE_SLOT_MAX_DATA) {
            return LIUQIN_AUTH_ERR_BAD_SLOT;
        }
        if ((s->slot_flags & ~LIUQIN_AUTH_SLOT_FLAG_KNOWN_MASK) != 0u) {
            return LIUQIN_AUTH_ERR_BAD_SLOT;
        }
        const bool present_flag = ((s->slot_flags & LIUQIN_AUTH_SLOT_FLAG_PRESENT) != 0u);
        if (bit_set) {
            if (!present_flag || s->data_len == 0u) {
                return LIUQIN_AUTH_ERR_BAD_SLOT;
            }
        } else {
            if (present_flag || s->data_len != 0u) {
                return LIUQIN_AUTH_ERR_BAD_SLOT;
            }
        }
    }
    return LIUQIN_AUTH_OK;
}

bool liuqin_auth_store_matches_identity(const LiuqinAuthStoreRecord *rec,
                                        const LiuqinAuthIdentity *id)
{
    if (!rec || !id || !id->valid) {
        return false;
    }
    if ((rec->flags & LIUQIN_AUTH_REC_FLAG_IDENTITY_BOUND) == 0u) {
        return false;
    }
    return ct_equal(rec->identity_binding, id->identity_binding, LIUQIN_AUTH_BINDING_LEN);
}

LiuqinAuthStatus liuqin_auth_store_set_slot(LiuqinAuthStoreRecord *rec,
                                            LiuqinAuthSlotId slot,
                                            const uint8_t *data,
                                            size_t len,
                                            uint16_t flags,
                                            uint64_t epoch)
{
    if (!rec || !data) {
        return LIUQIN_AUTH_ERR_NULL;
    }
    const LiuqinAuthStatus vst = liuqin_auth_store_validate(rec);
    if (vst != LIUQIN_AUTH_OK) {
        return vst;
    }
    if (!valid_slot_id(slot) || len == 0u || len > LIUQIN_AUTH_STORE_SLOT_MAX_DATA) {
        return LIUQIN_AUTH_ERR_BAD_SLOT;
    }
    if ((flags & ~LIUQIN_AUTH_SLOT_FLAG_KNOWN_MASK) != 0u) {
        return LIUQIN_AUTH_ERR_INVALID_ARG;
    }

    LiuqinAuthSlot *s = &rec->slots[(uint32_t)slot];
    secure_memzero(s->data, sizeof(s->data));
    memcpy(s->data, data, len);
    s->data_len      = (uint16_t)len;
    s->slot_flags    = (uint16_t)(flags | LIUQIN_AUTH_SLOT_FLAG_PRESENT);
    s->generation   += 1u;
    s->updated_epoch = epoch;

    rec->slot_bitmap |= (1u << (uint32_t)slot);
    rec->sequence    += 1ULL;
    return LIUQIN_AUTH_OK;
}

LiuqinAuthStatus liuqin_auth_store_get_slot(const LiuqinAuthStoreRecord *rec,
                                            LiuqinAuthSlotId slot,
                                            uint8_t *out_buf,
                                            size_t out_cap,
                                            size_t *out_len,
                                            uint16_t *out_flags)
{
    if (!rec || !out_len) {
        return LIUQIN_AUTH_ERR_NULL;
    }
    *out_len = 0u;
    if (out_flags) {
        *out_flags = 0u;
    }
    const LiuqinAuthStatus vst = liuqin_auth_store_validate(rec);
    if (vst != LIUQIN_AUTH_OK) {
        return vst;
    }
    if (!valid_slot_id(slot)) {
        return LIUQIN_AUTH_ERR_BAD_SLOT;
    }

    if ((rec->slot_bitmap & (1u << (uint32_t)slot)) == 0u) {
        return LIUQIN_AUTH_ERR_NOT_FOUND;
    }
    const LiuqinAuthSlot *s = &rec->slots[(uint32_t)slot];
    *out_len = (size_t)s->data_len;
    if (out_flags) {
        *out_flags = s->slot_flags;
    }
    if (!out_buf) {
        return LIUQIN_AUTH_ERR_NULL;
    }
    if (out_cap < (size_t)s->data_len) {
        return LIUQIN_AUTH_ERR_TOO_SMALL;
    }
    memcpy(out_buf, s->data, (size_t)s->data_len);
    return LIUQIN_AUTH_OK;
}

LiuqinAuthStatus liuqin_auth_store_clear_slot(LiuqinAuthStoreRecord *rec,
                                              LiuqinAuthSlotId slot)
{
    if (!rec) {
        return LIUQIN_AUTH_ERR_NULL;
    }
    const LiuqinAuthStatus vst = liuqin_auth_store_validate(rec);
    if (vst != LIUQIN_AUTH_OK) {
        return vst;
    }
    if (!valid_slot_id(slot)) {
        return LIUQIN_AUTH_ERR_BAD_SLOT;
    }

    LiuqinAuthSlot *s = &rec->slots[(uint32_t)slot];
    secure_memzero(s->data, sizeof(s->data));
    s->data_len      = 0u;
    s->slot_flags    = 0u;
    s->generation   += 1u;
    s->updated_epoch = 0ULL;

    rec->slot_bitmap &= ~(1u << (uint32_t)slot);
    rec->sequence    += 1ULL;
    return LIUQIN_AUTH_OK;
}

LiuqinAuthStatus liuqin_auth_store_serialize(const LiuqinAuthStoreRecord *rec,
                                             uint8_t *out_buf,
                                             size_t out_len)
{
    if (!rec || !out_buf) {
        return LIUQIN_AUTH_ERR_NULL;
    }
    if (out_len < LIUQIN_AUTH_STORE_RECORD_BYTES) {
        return LIUQIN_AUTH_ERR_TOO_SMALL;
    }
    const LiuqinAuthStatus vst = liuqin_auth_store_validate(rec);
    if (vst != LIUQIN_AUTH_OK) {
        return vst;
    }

    memset(out_buf, 0, LIUQIN_AUTH_STORE_RECORD_BYTES);

    /* Header [0..47] */
    wr32_le(out_buf + 0u,  rec->magic);
    wr16_le(out_buf + 4u,  rec->version);
    wr16_le(out_buf + 6u,  rec->record_size);
    wr64_le(out_buf + 8u,  rec->sequence);
    wr32_le(out_buf + 16u, rec->flags);
    wr32_le(out_buf + 20u, rec->board_id);
    wr32_le(out_buf + 24u, rec->soc_id);
    wr32_le(out_buf + 28u, rec->slot_bitmap);
    memcpy(out_buf + 32u, rec->identity_binding, LIUQIN_AUTH_BINDING_LEN);

    /* 4 Opaque Token Slots [48..495] */
    for (uint32_t i = 0u; i < LIUQIN_AUTH_STORE_SLOT_COUNT; ++i) {
        uint8_t *slot_p = out_buf + LIUQIN_AUTH_STORE_HEADER_BYTES +
                          ((size_t)i * LIUQIN_AUTH_STORE_SLOT_WIRE_BYTES);
        const LiuqinAuthSlot *s = &rec->slots[i];
        wr16_le(slot_p + 0u, s->data_len);
        wr16_le(slot_p + 2u, s->slot_flags);
        wr32_le(slot_p + 4u, s->generation);
        wr64_le(slot_p + 8u, s->updated_epoch);
        if (s->data_len > 0u) {
            memcpy(slot_p + LIUQIN_AUTH_STORE_SLOT_HDR_BYTES, s->data, (size_t)s->data_len);
        }
    }

    /* Reserved [496..507] already zeroed; CRC32 [508..511] over [0..507]. */
    const uint32_t crc = liuqin_auth_crc32(out_buf, LIUQIN_AUTH_STORE_CRC_OFFSET);
    wr32_le(out_buf + LIUQIN_AUTH_STORE_CRC_OFFSET, crc);
    return LIUQIN_AUTH_OK;
}

LiuqinAuthStatus liuqin_auth_store_deserialize(const uint8_t *in_buf,
                                               size_t in_len,
                                               LiuqinAuthStoreRecord *out_rec)
{
    if (!in_buf || !out_rec) {
        return LIUQIN_AUTH_ERR_NULL;
    }
    if (in_len < LIUQIN_AUTH_STORE_RECORD_BYTES) {
        return LIUQIN_AUTH_ERR_TOO_SMALL;
    }

    const uint32_t magic = rd32_le(in_buf + 0u);
    if (magic != LIUQIN_AUTH_STORE_MAGIC) {
        return LIUQIN_AUTH_ERR_BAD_MAGIC;
    }
    const uint16_t version = rd16_le(in_buf + 4u);
    if (version != LIUQIN_AUTH_STORE_VERSION) {
        return LIUQIN_AUTH_ERR_BAD_VERSION;
    }
    const uint16_t rsize = rd16_le(in_buf + 6u);
    if (rsize != LIUQIN_AUTH_STORE_RECORD_BYTES) {
        return LIUQIN_AUTH_ERR_BAD_SIZE;
    }

    const uint32_t stored_crc = rd32_le(in_buf + LIUQIN_AUTH_STORE_CRC_OFFSET);
    const uint32_t calc_crc   = liuqin_auth_crc32(in_buf, LIUQIN_AUTH_STORE_CRC_OFFSET);
    if (stored_crc != calc_crc) {
        return LIUQIN_AUTH_ERR_BAD_CRC;
    }

    /* Verify reserved trailer bytes [496..507] are zeroed. */
    const size_t res_off = LIUQIN_AUTH_STORE_HEADER_BYTES +
                           (LIUQIN_AUTH_STORE_SLOT_COUNT * LIUQIN_AUTH_STORE_SLOT_WIRE_BYTES);
    for (size_t i = 0u; i < LIUQIN_AUTH_STORE_RESERVED_BYTES; ++i) {
        if (in_buf[res_off + i] != 0u) {
            return LIUQIN_AUTH_ERR_BAD_FIELD;
        }
    }

    LiuqinAuthStoreRecord tmp;
    memset(&tmp, 0, sizeof(tmp));
    tmp.magic       = magic;
    tmp.version     = version;
    tmp.record_size = rsize;
    tmp.sequence    = rd64_le(in_buf + 8u);
    tmp.flags       = rd32_le(in_buf + 16u);
    tmp.board_id    = rd32_le(in_buf + 20u);
    tmp.soc_id      = rd32_le(in_buf + 24u);
    tmp.slot_bitmap = rd32_le(in_buf + 28u);
    memcpy(tmp.identity_binding, in_buf + 32u, LIUQIN_AUTH_BINDING_LEN);
    tmp.crc32       = stored_crc;

    for (uint32_t i = 0u; i < LIUQIN_AUTH_STORE_SLOT_COUNT; ++i) {
        const uint8_t *slot_p = in_buf + LIUQIN_AUTH_STORE_HEADER_BYTES +
                                ((size_t)i * LIUQIN_AUTH_STORE_SLOT_WIRE_BYTES);
        LiuqinAuthSlot *s = &tmp.slots[i];
        s->data_len      = rd16_le(slot_p + 0u);
        s->slot_flags    = rd16_le(slot_p + 2u);
        s->generation    = rd32_le(slot_p + 4u);
        s->updated_epoch = rd64_le(slot_p + 8u);
        if (s->data_len > LIUQIN_AUTH_STORE_SLOT_MAX_DATA) {
            secure_memzero(&tmp, sizeof(tmp));
            return LIUQIN_AUTH_ERR_BAD_SLOT;
        }
        const uint8_t *data_p = slot_p + LIUQIN_AUTH_STORE_SLOT_HDR_BYTES;
        if (s->data_len > 0u) {
            memcpy(s->data, data_p, (size_t)s->data_len);
        }
        /* Reject non-zero trailing garbage after data_len inside fixed slot. */
        for (size_t j = (size_t)s->data_len; j < LIUQIN_AUTH_STORE_SLOT_MAX_DATA; ++j) {
            if (data_p[j] != 0u) {
                secure_memzero(&tmp, sizeof(tmp));
                return LIUQIN_AUTH_ERR_BAD_SLOT;
            }
        }
    }

    const LiuqinAuthStatus vst = liuqin_auth_store_validate(&tmp);
    if (vst != LIUQIN_AUTH_OK) {
        secure_memzero(&tmp, sizeof(tmp));
        return vst;
    }

    *out_rec = tmp;
    secure_memzero(&tmp, sizeof(tmp));
    return LIUQIN_AUTH_OK;
}

LiuqinAuthStatus liuqin_auth_store_load_ab(const uint8_t *copy_a,
                                           size_t len_a,
                                           const uint8_t *copy_b,
                                           size_t len_b,
                                           LiuqinAuthStoreRecord *out_rec,
                                           LiuqinAuthAbSelect *out_sel)
{
    if (!out_rec) {
        return LIUQIN_AUTH_ERR_NULL;
    }

    LiuqinAuthStoreRecord rec_a;
    LiuqinAuthStoreRecord rec_b;
    memset(&rec_a, 0, sizeof(rec_a));
    memset(&rec_b, 0, sizeof(rec_b));

    const LiuqinAuthStatus st_a = copy_a
                                      ? liuqin_auth_store_deserialize(copy_a, len_a, &rec_a)
                                      : LIUQIN_AUTH_ERR_NULL;
    const LiuqinAuthStatus st_b = copy_b
                                      ? liuqin_auth_store_deserialize(copy_b, len_b, &rec_b)
                                      : LIUQIN_AUTH_ERR_NULL;

    LiuqinAuthAbSelect sel;
    memset(&sel, 0, sizeof(sel));
    sel.a_valid  = (st_a == LIUQIN_AUTH_OK);
    sel.b_valid  = (st_b == LIUQIN_AUTH_OK);
    sel.status_a = st_a;
    sel.status_b = st_b;

    if (sel.a_valid && sel.b_valid) {
        if (rec_b.sequence > rec_a.sequence) {
            *out_rec            = rec_b;
            sel.selected_bank   = LIUQIN_AUTH_BANK_B;
            sel.next_write_bank = LIUQIN_AUTH_BANK_A;
        } else {
            *out_rec            = rec_a;
            sel.selected_bank   = LIUQIN_AUTH_BANK_A;
            sel.next_write_bank = LIUQIN_AUTH_BANK_B;
        }
        sel.other_corrupt = false;
        if (out_sel) {
            *out_sel = sel;
        }
        secure_memzero(&rec_a, sizeof(rec_a));
        secure_memzero(&rec_b, sizeof(rec_b));
        return LIUQIN_AUTH_OK;
    }

    if (sel.a_valid) {
        *out_rec            = rec_a;
        sel.selected_bank   = LIUQIN_AUTH_BANK_A;
        sel.next_write_bank = LIUQIN_AUTH_BANK_B;
        sel.other_corrupt   = true;
        if (out_sel) {
            *out_sel = sel;
        }
        secure_memzero(&rec_a, sizeof(rec_a));
        return LIUQIN_AUTH_OK;
    }

    if (sel.b_valid) {
        *out_rec            = rec_b;
        sel.selected_bank   = LIUQIN_AUTH_BANK_B;
        sel.next_write_bank = LIUQIN_AUTH_BANK_A;
        sel.other_corrupt   = true;
        if (out_sel) {
            *out_sel = sel;
        }
        secure_memzero(&rec_b, sizeof(rec_b));
        return LIUQIN_AUTH_OK;
    }

    if (out_sel) {
        *out_sel = sel;
    }
    return (st_a != LIUQIN_AUTH_ERR_NULL) ? st_a : st_b;
}
