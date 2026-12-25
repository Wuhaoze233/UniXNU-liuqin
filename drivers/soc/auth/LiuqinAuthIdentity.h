/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Xiaomi Pad 6 Pro (liuqin, Qualcomm SM8475 / Snapdragon 8+ Gen 1)
 * Phase 5 Deterministic Hardware-Bound Platform Identity (Mac17,11) &
 * Persistent AppleAuthStore Dual-Copy A/B NVRAM Record ('LQAS').
 *
 * Security & Stability Guarantees:
 *   - Platform identity (Serial, MLB, ROM, RFC 4122 v5 UUID) is derived strictly
 *     from non-volatile board hardware entropy (/chosen/unique-chip-id + optional
 *     persistent factory wlan_mac.bin) via self-contained FIPS 180-4 SHA-256.
 *   - NEVER reads or hashes volatile /chosen/random-seed (which would rotate
 *     platform identity every boot and invalidate Apple ID / iCloud / Push tokens).
 *   - AppleAuthStore NVRAM record ('LQAS', 512 bytes) holds opaque token slots
 *     (Apple ID, Keychain, FairPlay, Push) with monotonic sequence counter,
 *     IEEE 802.3 CRC-32 integrity, identity binding, and dual-copy A/B atomic
 *     recovery. Zero personal secrets are ever hardcoded.
 *
 * Pure ISO C11, zero dynamic allocation, zero floating point, zero external deps.
 * Compatible with Linux host tests and arm64e-apple-ios27.0 (-mkernel -Werror).
 */

#ifndef LIUQIN_AUTH_IDENTITY_H
#define LIUQIN_AUTH_IDENTITY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------
 * Platform Identity Constants (aligned with boards/liuqin/board.toml)
 * ------------------------------------------------------------------------- */

#define LIUQIN_AUTH_MAC_MODEL             "Mac17,11"
#define LIUQIN_AUTH_TARGET_TYPE           "K114c"
#define LIUQIN_AUTH_TARGET_SUB_TYPE       "K114cAP"
#define LIUQIN_AUTH_BOARD_ID              0x10008u
#define LIUQIN_AUTH_SOC_ID                531u

#define LIUQIN_AUTH_MIN_CHIP_ID_BYTES     4u
#define LIUQIN_AUTH_MAX_CHIP_ID_BYTES     64u

#define LIUQIN_AUTH_SERIAL_LEN            12u
#define LIUQIN_AUTH_MLB_LEN               17u
#define LIUQIN_AUTH_ROM_LEN               6u
#define LIUQIN_AUTH_UUID_BYTES            16u
#define LIUQIN_AUTH_UUID_STR_LEN          36u
#define LIUQIN_AUTH_BINDING_LEN           16u

/* Apple-safe uppercase alphanumeric alphabet: subset of base-34 excluding all
 * visually ambiguous characters {I, O, Q, U} (32 = 2^5 symbols, zero bias). */
#define LIUQIN_AUTH_SAFE_ALPHABET         "0123456789ABCDEFGHJKLMNPRSTVWXYZ"
#define LIUQIN_AUTH_SAFE_ALPHABET_LEN     32u

/* -------------------------------------------------------------------------
 * AppleAuthStore Persistent NVRAM Record Constants ('LQAS', 512 bytes)
 * ------------------------------------------------------------------------- */

#define LIUQIN_AUTH_STORE_MAGIC           0x5341514Cu /* 'L','Q','A','S' LE */
#define LIUQIN_AUTH_STORE_VERSION         1u
#define LIUQIN_AUTH_STORE_RECORD_BYTES    512u
#define LIUQIN_AUTH_STORE_HEADER_BYTES    48u
#define LIUQIN_AUTH_STORE_SLOT_COUNT      4u
#define LIUQIN_AUTH_STORE_SLOT_HDR_BYTES  16u
#define LIUQIN_AUTH_STORE_SLOT_MAX_DATA   96u
#define LIUQIN_AUTH_STORE_SLOT_WIRE_BYTES 112u        /* 16 + 96 */
#define LIUQIN_AUTH_STORE_RESERVED_BYTES  12u
#define LIUQIN_AUTH_STORE_CRC_OFFSET      508u

/* Record-level flags */
#define LIUQIN_AUTH_REC_FLAG_IDENTITY_BOUND (1u << 0)
#define LIUQIN_AUTH_REC_FLAG_SEALED         (1u << 1)
#define LIUQIN_AUTH_REC_FLAG_KNOWN_MASK     0x00000003u

/* Per-slot flags */
#define LIUQIN_AUTH_SLOT_FLAG_PRESENT       (1u << 0)
#define LIUQIN_AUTH_SLOT_FLAG_SEALED        (1u << 1)
#define LIUQIN_AUTH_SLOT_FLAG_PERSISTENT    (1u << 2)
#define LIUQIN_AUTH_SLOT_FLAG_KNOWN_MASK    0x0007u

/* Dual-copy A/B bank identifiers */
#define LIUQIN_AUTH_BANK_A                  0u
#define LIUQIN_AUTH_BANK_B                  1u

/* -------------------------------------------------------------------------
 * Status Codes & Enumerations
 * ------------------------------------------------------------------------- */

typedef enum LiuqinAuthStatus {
    LIUQIN_AUTH_OK                =  0,
    LIUQIN_AUTH_ERR_NULL          = -1,
    LIUQIN_AUTH_ERR_INVALID_ARG   = -2,
    LIUQIN_AUTH_ERR_BAD_ENTROPY   = -3,
    LIUQIN_AUTH_ERR_BAD_MAC       = -4,
    LIUQIN_AUTH_ERR_TOO_SMALL     = -5,
    LIUQIN_AUTH_ERR_BAD_MAGIC     = -6,
    LIUQIN_AUTH_ERR_BAD_VERSION   = -7,
    LIUQIN_AUTH_ERR_BAD_SIZE      = -8,
    LIUQIN_AUTH_ERR_BAD_BOARD     = -9,
    LIUQIN_AUTH_ERR_BAD_CRC       = -10,
    LIUQIN_AUTH_ERR_BAD_FIELD     = -11,
    LIUQIN_AUTH_ERR_BAD_SLOT      = -12,
    LIUQIN_AUTH_ERR_NOT_FOUND     = -13,
    LIUQIN_AUTH_ERR_STATE         = -14
} LiuqinAuthStatus;

typedef enum LiuqinAuthSlotId {
    LIUQIN_AUTH_SLOT_APPLE_ID = 0u, /* Opaque Apple ID / GSAuth session token */
    LIUQIN_AUTH_SLOT_KEYCHAIN = 1u, /* Opaque Keychain / iCloud sync anchor */
    LIUQIN_AUTH_SLOT_FAIRPLAY = 2u, /* Opaque FairPlay / ADI device key material */
    LIUQIN_AUTH_SLOT_PUSH     = 3u  /* Opaque APNs / Push identity token */
} LiuqinAuthSlotId;

/* -------------------------------------------------------------------------
 * Self-Contained FIPS 180-4 SHA-256 & IEEE 802.3 CRC-32
 * ------------------------------------------------------------------------- */

typedef struct LiuqinAuthSha256Ctx {
    uint32_t state[8];
    uint64_t total_bytes;
    uint8_t  buf[64];
    uint32_t buf_len;
} LiuqinAuthSha256Ctx;

void liuqin_auth_sha256_init(LiuqinAuthSha256Ctx *ctx);
void liuqin_auth_sha256_update(LiuqinAuthSha256Ctx *ctx, const uint8_t *data, size_t len);
void liuqin_auth_sha256_final(LiuqinAuthSha256Ctx *ctx, uint8_t out[32]);
void liuqin_auth_sha256(const uint8_t *data, size_t len, uint8_t out[32]);
uint32_t liuqin_auth_crc32(const uint8_t *data, size_t len);

/* -------------------------------------------------------------------------
 * Deterministic Hardware-Bound Platform Identity (Mac17,11)
 * ------------------------------------------------------------------------- */

typedef struct LiuqinAuthEntropy {
    const uint8_t *unique_chip_id;     /* Non-volatile /chosen/unique-chip-id (4..64 B) */
    size_t         unique_chip_id_len;
    const uint8_t *wlan_mac_blob;      /* Optional persistent wlan_mac.bin (raw 6 B or ASCII) */
    size_t         wlan_mac_blob_len;
} LiuqinAuthEntropy;

typedef struct LiuqinAuthIdentity {
    char    mac_model[16];                           /* "Mac17,11" */
    char    target_type[16];                         /* "K114c" */
    char    serial[LIUQIN_AUTH_SERIAL_LEN + 1u];     /* 12-char Apple-safe serial */
    char    mlb[LIUQIN_AUTH_MLB_LEN + 1u];           /* 17-char MLB */
    uint8_t rom[LIUQIN_AUTH_ROM_LEN];                /* 6-byte unicast ROM */
    char    rom_hex[LIUQIN_AUTH_ROM_LEN * 2u + 1u];  /* 12 uppercase hex chars */
    uint8_t uuid_bytes[LIUQIN_AUTH_UUID_BYTES];      /* 16-byte RFC 4122 v5 UUID */
    char    uuid_str[LIUQIN_AUTH_UUID_STR_LEN + 1u]; /* Canonical 36-char UUID */
    uint8_t identity_binding[LIUQIN_AUTH_BINDING_LEN];
    bool    rom_from_wlan_mac;
    bool    valid;
} LiuqinAuthIdentity;

bool liuqin_auth_mac_valid(const uint8_t mac[6]);
bool liuqin_auth_parse_wlan_mac(const uint8_t *blob, size_t len, uint8_t out_mac[6]);

bool liuqin_auth_is_valid_serial(const char *serial);
bool liuqin_auth_is_valid_mlb(const char *mlb);
bool liuqin_auth_is_valid_uuid_v5(const char *uuid_str);

LiuqinAuthStatus liuqin_auth_derive_identity(const LiuqinAuthEntropy *entropy,
                                             LiuqinAuthIdentity *out_id);

/* -------------------------------------------------------------------------
 * Persistent AppleAuthStore NVRAM Record ('LQAS', 512 bytes, A/B dual-copy)
 * ------------------------------------------------------------------------- */

typedef struct LiuqinAuthSlot {
    uint16_t data_len;
    uint16_t slot_flags;
    uint32_t generation;
    uint64_t updated_epoch;
    uint8_t  data[LIUQIN_AUTH_STORE_SLOT_MAX_DATA];
} LiuqinAuthSlot;

typedef struct LiuqinAuthStoreRecord {
    uint32_t       magic;
    uint16_t       version;
    uint16_t       record_size;
    uint64_t       sequence;
    uint32_t       flags;
    uint32_t       board_id;
    uint32_t       soc_id;
    uint32_t       slot_bitmap;
    uint8_t        identity_binding[LIUQIN_AUTH_BINDING_LEN];
    LiuqinAuthSlot slots[LIUQIN_AUTH_STORE_SLOT_COUNT];
    uint32_t       crc32;
} LiuqinAuthStoreRecord;

typedef struct LiuqinAuthAbSelect {
    uint8_t          selected_bank;   /* LIUQIN_AUTH_BANK_A or LIUQIN_AUTH_BANK_B */
    uint8_t          next_write_bank; /* Alternate bank for atomic ping-pong commit */
    bool             a_valid;
    bool             b_valid;
    bool             other_corrupt;
    LiuqinAuthStatus status_a;
    LiuqinAuthStatus status_b;
} LiuqinAuthAbSelect;

LiuqinAuthStatus liuqin_auth_store_init(LiuqinAuthStoreRecord *rec,
                                        const LiuqinAuthIdentity *identity_opt);
LiuqinAuthStatus liuqin_auth_store_validate(const LiuqinAuthStoreRecord *rec);
bool liuqin_auth_store_matches_identity(const LiuqinAuthStoreRecord *rec,
                                        const LiuqinAuthIdentity *id);

LiuqinAuthStatus liuqin_auth_store_set_slot(LiuqinAuthStoreRecord *rec,
                                            LiuqinAuthSlotId slot,
                                            const uint8_t *data,
                                            size_t len,
                                            uint16_t flags,
                                            uint64_t epoch);

LiuqinAuthStatus liuqin_auth_store_get_slot(const LiuqinAuthStoreRecord *rec,
                                            LiuqinAuthSlotId slot,
                                            uint8_t *out_buf,
                                            size_t out_cap,
                                            size_t *out_len,
                                            uint16_t *out_flags);

LiuqinAuthStatus liuqin_auth_store_clear_slot(LiuqinAuthStoreRecord *rec,
                                              LiuqinAuthSlotId slot);

LiuqinAuthStatus liuqin_auth_store_serialize(const LiuqinAuthStoreRecord *rec,
                                             uint8_t *out_buf,
                                             size_t out_len);

LiuqinAuthStatus liuqin_auth_store_deserialize(const uint8_t *in_buf,
                                               size_t in_len,
                                               LiuqinAuthStoreRecord *out_rec);

LiuqinAuthStatus liuqin_auth_store_load_ab(const uint8_t *copy_a,
                                           size_t len_a,
                                           const uint8_t *copy_b,
                                           size_t len_b,
                                           LiuqinAuthStoreRecord *out_rec,
                                           LiuqinAuthAbSelect *out_sel);

/* -------------------------------------------------------------------------
 * IOKit / Host AppleAuthStore Bridge C ABI (LiuqinSensorsAuthDriver.cpp)
 * ------------------------------------------------------------------------- */

typedef struct LiuqinAuthBridgeStatus {
    bool     initialized;
    bool     identity_valid;
    bool     rom_from_wlan_mac;
    bool     nvram_loaded;
    bool     nvram_dirty;
    bool     recovery_triggered;
    uint8_t  active_bank;
    uint8_t  next_write_bank;
    uint32_t slot_bitmap;
    uint64_t sequence;
    char     mac_model[16];
    char     serial[LIUQIN_AUTH_SERIAL_LEN + 1u];
    char     mlb[LIUQIN_AUTH_MLB_LEN + 1u];
    uint8_t  rom[LIUQIN_AUTH_ROM_LEN];
    char     uuid_str[LIUQIN_AUTH_UUID_STR_LEN + 1u];
} LiuqinAuthBridgeStatus;

LiuqinAuthStatus liuqin_auth_bridge_init(const LiuqinAuthEntropy *entropy);
void liuqin_auth_bridge_shutdown(void);
LiuqinAuthStatus liuqin_auth_bridge_get_identity(LiuqinAuthIdentity *out_id);
LiuqinAuthStatus liuqin_auth_bridge_load_nvram_ab(const uint8_t *copy_a,
                                                  size_t len_a,
                                                  const uint8_t *copy_b,
                                                  size_t len_b,
                                                  LiuqinAuthAbSelect *out_sel);
LiuqinAuthStatus liuqin_auth_bridge_put_slot(LiuqinAuthSlotId slot,
                                             const uint8_t *data,
                                             size_t len,
                                             uint16_t flags,
                                             uint64_t epoch);
LiuqinAuthStatus liuqin_auth_bridge_get_slot(LiuqinAuthSlotId slot,
                                             uint8_t *out_buf,
                                             size_t out_cap,
                                             size_t *out_len,
                                             uint16_t *out_flags);
LiuqinAuthStatus liuqin_auth_bridge_clear_slot(LiuqinAuthSlotId slot);
LiuqinAuthStatus liuqin_auth_bridge_commit_nvram(uint8_t *out_buf,
                                                 size_t out_len,
                                                 uint8_t *out_target_bank);
LiuqinAuthStatus liuqin_auth_bridge_get_status(LiuqinAuthBridgeStatus *out_status);

#ifdef KERNEL
void liuqin_sensors_auth_start_services(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* LIUQIN_AUTH_IDENTITY_H */
