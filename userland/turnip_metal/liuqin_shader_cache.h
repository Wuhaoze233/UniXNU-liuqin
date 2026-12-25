/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Xiaomi Pad 6 Pro (liuqin, Qualcomm SM8475 / Adreno 730.1, gpu_id 0x07030001)
 * Phase 3 TurnipMetal Persistent SHA-256 Disk Pipeline Cache for IR3 Shaders.
 *
 * Implements:
 *   - Directory sharding by first 2 lowercase hex chars of the 32-byte
 *     deterministic SHA-256 cache key (<root>/<ab>/<64-hex>.ir3c).
 *   - Self-verifying little-endian binary cache envelope ('LQIR' v1):
 *       magic ('LQIR'), version (1), gpu_id (0x07030001), nir_ir3_abi_rev,
 *       32-byte cache key, Adreno 730 metadata (full/half register counts,
 *       wave size, shared memory bytes, scratch bytes, const_len_vec4,
 *       branchstack, stage, flags, IR3 binary length), and IEEE 802.3 CRC-32
 *       covering header + IR3 payload.
 *   - Crash-safe atomic publication (write -> fsync -> rename -> dir fsync).
 *   - Automatic self-eviction of corrupted, truncated, or mismatched-GPU
 *     cache entries on read.
 *   - Bounded total-bytes LRU eviction policy (default 128 MiB cap).
 *
 * Portable ISO C11 / C++17 header-only implementation for Linux & macOS.
 */

#ifndef LIUQIN_SHADER_CACHE_H
#define LIUQIN_SHADER_CACHE_H

#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE) && !defined(_GNU_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstringop-overread"
#endif
#include "liuqin_shader_compiler_ipc.h"
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

#if defined(__APPLE__) || defined(__USE_XOPEN2K8) || \
    (!defined(__GLIBC__) && defined(_POSIX_C_SOURCE) && (_POSIX_C_SOURCE >= 200809L))
#define LIUQIN_CACHE_HAVE_POSIX2008_TIME 1
#else
#define LIUQIN_CACHE_HAVE_POSIX2008_TIME 0
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------
 * Cache format constants & hard limits
 * ------------------------------------------------------------------------- */

#define LIUQIN_CACHE_MAGIC              0x5249514Cu /* 'L','Q','I','R' little-endian */
#define LIUQIN_CACHE_VERSION            1u
#define LIUQIN_CACHE_HDR_BYTES          96u
#define LIUQIN_CACHE_GPU_ID_ADRENO730   LIUQIN_SC_GPU_ID_ADRENO730
#define LIUQIN_CACHE_DEFAULT_MAX_BYTES  (128ULL * 1024ULL * 1024ULL) /* 128 MiB */
#define LIUQIN_CACHE_MAX_SCRATCH_BYTES  65536u /* 64 KiB per-fiber private scratch */
#define LIUQIN_CACHE_WAVE_SIZE_SINGLE   64u
#define LIUQIN_CACHE_WAVE_SIZE_DOUBLE   128u
#define LIUQIN_CACHE_MAX_PATH           1024u
#define LIUQIN_CACHE_HEX_LEN            64u
#define LIUQIN_CACHE_SHARD_HEX_LEN      2u

typedef enum LiuqinCacheStatus {
    LIUQIN_CACHE_OK               = 0,
    LIUQIN_CACHE_MISS             = 1,
    LIUQIN_CACHE_ERR_INVALID_ARG  = -1,
    LIUQIN_CACHE_ERR_TOO_SMALL    = -2,
    LIUQIN_CACHE_ERR_BAD_MAGIC    = -3,
    LIUQIN_CACHE_ERR_BAD_VERSION  = -4,
    LIUQIN_CACHE_ERR_GPU_MISMATCH = -5,
    LIUQIN_CACHE_ERR_ABI_MISMATCH = -6,
    LIUQIN_CACHE_ERR_KEY_MISMATCH = -7,
    LIUQIN_CACHE_ERR_BAD_CRC      = -8,
    LIUQIN_CACHE_ERR_BAD_META     = -9,
    LIUQIN_CACHE_ERR_BOUNDS       = -10,
    LIUQIN_CACHE_ERR_IO           = -11,
    LIUQIN_CACHE_ERR_NO_MEM       = -12
} LiuqinCacheStatus;

typedef struct LiuqinCacheMetadata {
    uint32_t gpu_id;
    uint32_t nir_ir3_abi_rev;
    uint32_t stage;            /* LiuqinScStage (1..4) */
    uint32_t full_regs;        /* <= LIUQIN_SC_A730_MAX_FULL_REGS (48) */
    uint32_t half_regs;        /* <= LIUQIN_SC_A730_MAX_HALF_REGS (48) */
    uint32_t wave_size;        /* 64 or 128 on Adreno 730.1 */
    uint32_t shared_mem_bytes; /* <= LIUQIN_SC_A730_MAX_SHARED_MEM (32768) */
    uint32_t scratch_bytes;    /* <= LIUQIN_CACHE_MAX_SCRATCH_BYTES (65536) */
    uint32_t const_len_vec4;
    uint32_t branchstack;
    uint32_t flags;
    uint32_t ir3_bytes;        /* >= 8, multiple of 8, <= 2 MiB */
} LiuqinCacheMetadata;

typedef struct LiuqinCacheEnvelopeHeader {
    uint32_t            magic;
    uint32_t            version;
    uint8_t             cache_key[32];
    LiuqinCacheMetadata meta;
    uint32_t            crc32;
} LiuqinCacheEnvelopeHeader;

typedef struct LiuqinCacheStats {
    uint64_t hits;
    uint64_t misses;
    uint64_t puts;
    uint64_t self_evictions;
    uint64_t lru_evictions;
    uint64_t total_bytes;
    uint64_t entry_count;
} LiuqinCacheStats;

typedef struct LiuqinShaderCache {
    char             root_dir[LIUQIN_CACHE_MAX_PATH];
    uint32_t         expected_gpu_id;
    uint64_t         max_bytes;
    uint64_t         temp_seq;
    uint64_t         last_touch_ns;
    LiuqinCacheStats stats;
    bool             initialized;
} LiuqinShaderCache;

/* -------------------------------------------------------------------------
 * Hex formatting & sharded path builders
 * ------------------------------------------------------------------------- */

static inline void liuqin_cache_key_to_hex(const uint8_t key[32], char out_hex[65])
{
    static const char kHex[] = "0123456789abcdef";
    for (size_t i = 0u; i < 32u; ++i) {
        out_hex[2u * i]      = kHex[(key[i] >> 4u) & 0x0Fu];
        out_hex[2u * i + 1u] = kHex[key[i] & 0x0Fu];
    }
    out_hex[64] = '\0';
}

static inline bool lq_cache_is_lower_hex2(const char *name)
{
    if (!name) {
        return false;
    }
    if (name[0] == '\0' || name[1] == '\0' || name[2] != '\0') {
        return false;
    }
    for (size_t i = 0u; i < 2u; ++i) {
        const char c = name[i];
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!ok) {
            return false;
        }
    }
    return true;
}

static inline bool lq_cache_has_ir3c_suffix(const char *name)
{
    static const char kSuffix[] = ".ir3c";
    if (!name) {
        return false;
    }
    const size_t nlen = strlen(name);
    const size_t slen = sizeof(kSuffix) - 1u;
    if (nlen != LIUQIN_CACHE_HEX_LEN + slen) {
        return false;
    }
    for (size_t i = 0u; i < LIUQIN_CACHE_HEX_LEN; ++i) {
        const char c = name[i];
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!ok) {
            return false;
        }
    }
    return memcmp(name + LIUQIN_CACHE_HEX_LEN, kSuffix, slen) == 0;
}

static inline LiuqinCacheStatus liuqin_cache_format_shard_dir(
    const char *root_dir,
    const uint8_t key[32],
    char *out_buf,
    size_t out_cap)
{
    if (!root_dir || root_dir[0] == '\0' || !key || !out_buf || out_cap == 0u) {
        return LIUQIN_CACHE_ERR_INVALID_ARG;
    }
    char hex[65];
    liuqin_cache_key_to_hex(key, hex);
    const int n = snprintf(out_buf, out_cap, "%s/%.2s", root_dir, hex);
    if (n < 0 || (size_t)n >= out_cap) {
        return LIUQIN_CACHE_ERR_TOO_SMALL;
    }
    return LIUQIN_CACHE_OK;
}

static inline LiuqinCacheStatus liuqin_cache_format_entry_path(
    const char *root_dir,
    const uint8_t key[32],
    char *out_buf,
    size_t out_cap)
{
    if (!root_dir || root_dir[0] == '\0' || !key || !out_buf || out_cap == 0u) {
        return LIUQIN_CACHE_ERR_INVALID_ARG;
    }
    char hex[65];
    liuqin_cache_key_to_hex(key, hex);
    const int n = snprintf(out_buf, out_cap, "%s/%.2s/%s.ir3c", root_dir, hex, hex);
    if (n < 0 || (size_t)n >= out_cap) {
        return LIUQIN_CACHE_ERR_TOO_SMALL;
    }
    return LIUQIN_CACHE_OK;
}

/* -------------------------------------------------------------------------
 * Self-verifying 'LQIR' v1 binary envelope codec
 * ------------------------------------------------------------------------- */

static inline LiuqinCacheStatus liuqin_cache_validate_meta(const LiuqinCacheMetadata *meta)
{
    if (!meta) {
        return LIUQIN_CACHE_ERR_INVALID_ARG;
    }
    if (meta->gpu_id == 0u) {
        return LIUQIN_CACHE_ERR_BAD_META;
    }
    if (meta->stage < LIUQIN_SC_STAGE_VERTEX || meta->stage > LIUQIN_SC_STAGE_TILE) {
        return LIUQIN_CACHE_ERR_BAD_META;
    }
    if (meta->full_regs > LIUQIN_SC_A730_MAX_FULL_REGS ||
        meta->half_regs > LIUQIN_SC_A730_MAX_HALF_REGS) {
        return LIUQIN_CACHE_ERR_BAD_META;
    }
    if (meta->wave_size != LIUQIN_CACHE_WAVE_SIZE_SINGLE &&
        meta->wave_size != LIUQIN_CACHE_WAVE_SIZE_DOUBLE) {
        return LIUQIN_CACHE_ERR_BAD_META;
    }
    if (meta->shared_mem_bytes > LIUQIN_SC_A730_MAX_SHARED_MEM ||
        meta->scratch_bytes > LIUQIN_CACHE_MAX_SCRATCH_BYTES) {
        return LIUQIN_CACHE_ERR_BAD_META;
    }
    if ((meta->flags & ~LIUQIN_SC_CFLAG_KNOWN_MASK) != 0u) {
        return LIUQIN_CACHE_ERR_BAD_META;
    }
    if (meta->ir3_bytes < LIUQIN_SC_IR3_INSN_BYTES ||
        meta->ir3_bytes > LIUQIN_SC_IPC_MAX_IR3_BYTES ||
        (meta->ir3_bytes % LIUQIN_SC_IR3_INSN_BYTES) != 0u) {
        return LIUQIN_CACHE_ERR_BOUNDS;
    }
    return LIUQIN_CACHE_OK;
}

static inline LiuqinCacheStatus liuqin_cache_encode_envelope(
    const uint8_t cache_key[32],
    const LiuqinCacheMetadata *meta,
    const uint8_t *ir3_binary,
    uint8_t *out_buf,
    size_t out_cap,
    size_t *out_len)
{
    if (!cache_key || !meta || !ir3_binary || !out_buf || !out_len) {
        return LIUQIN_CACHE_ERR_INVALID_ARG;
    }
    const LiuqinCacheStatus vst = liuqin_cache_validate_meta(meta);
    if (vst != LIUQIN_CACHE_OK) {
        return vst;
    }

    const size_t total = (size_t)LIUQIN_CACHE_HDR_BYTES + (size_t)meta->ir3_bytes;
    if (out_cap < total) {
        return LIUQIN_CACHE_ERR_TOO_SMALL;
    }

    lq_sc_wr32_le(out_buf + 0u,  LIUQIN_CACHE_MAGIC);
    lq_sc_wr32_le(out_buf + 4u,  LIUQIN_CACHE_VERSION);
    lq_sc_wr32_le(out_buf + 8u,  meta->gpu_id);
    lq_sc_wr32_le(out_buf + 12u, meta->nir_ir3_abi_rev);
    lq_sc_memcpy(out_buf + 16u, cache_key, 32u);
    lq_sc_wr32_le(out_buf + 48u, meta->stage);
    lq_sc_wr32_le(out_buf + 52u, meta->full_regs);
    lq_sc_wr32_le(out_buf + 56u, meta->half_regs);
    lq_sc_wr32_le(out_buf + 60u, meta->wave_size);
    lq_sc_wr32_le(out_buf + 64u, meta->shared_mem_bytes);
    lq_sc_wr32_le(out_buf + 68u, meta->scratch_bytes);
    lq_sc_wr32_le(out_buf + 72u, meta->const_len_vec4);
    lq_sc_wr32_le(out_buf + 76u, meta->branchstack);
    lq_sc_wr32_le(out_buf + 80u, meta->flags);
    lq_sc_wr32_le(out_buf + 84u, meta->ir3_bytes);
    lq_sc_wr32_le(out_buf + 88u, 0u); /* reserved */

    lq_sc_memcpy(out_buf + LIUQIN_CACHE_HDR_BYTES, ir3_binary, meta->ir3_bytes);

    uint32_t crc = lq_sc_crc32_update(0u, out_buf, 92u);
    crc = lq_sc_crc32_update(crc, out_buf + LIUQIN_CACHE_HDR_BYTES, meta->ir3_bytes);
    lq_sc_wr32_le(out_buf + 92u, crc);

    *out_len = total;
    return LIUQIN_CACHE_OK;
}

static inline LiuqinCacheStatus liuqin_cache_decode_envelope(
    const uint8_t *buf,
    size_t buf_len,
    const uint8_t *expected_key,
    uint32_t expected_gpu_id,
    uint32_t expected_abi_rev,
    LiuqinCacheEnvelopeHeader *out_hdr,
    const uint8_t **out_ir3_ptr)
{
    if (!buf || !out_hdr) {
        return LIUQIN_CACHE_ERR_INVALID_ARG;
    }
    lq_sc_memzero(out_hdr, sizeof(*out_hdr));
    if (out_ir3_ptr) {
        *out_ir3_ptr = NULL;
    }

    if (buf_len < LIUQIN_CACHE_HDR_BYTES) {
        return LIUQIN_CACHE_ERR_TOO_SMALL;
    }

    const uint32_t magic = lq_sc_rd32_le(buf + 0u);
    if (magic != LIUQIN_CACHE_MAGIC) {
        return LIUQIN_CACHE_ERR_BAD_MAGIC;
    }

    const uint32_t version = lq_sc_rd32_le(buf + 4u);
    if (version != LIUQIN_CACHE_VERSION) {
        return LIUQIN_CACHE_ERR_BAD_VERSION;
    }

    const uint32_t reserved = lq_sc_rd32_le(buf + 88u);
    if (reserved != 0u) {
        return LIUQIN_CACHE_ERR_BAD_META;
    }

    LiuqinCacheMetadata meta;
    lq_sc_memzero(&meta, sizeof(meta));
    meta.gpu_id           = lq_sc_rd32_le(buf + 8u);
    meta.nir_ir3_abi_rev  = lq_sc_rd32_le(buf + 12u);
    meta.stage            = lq_sc_rd32_le(buf + 48u);
    meta.full_regs        = lq_sc_rd32_le(buf + 52u);
    meta.half_regs        = lq_sc_rd32_le(buf + 56u);
    meta.wave_size        = lq_sc_rd32_le(buf + 60u);
    meta.shared_mem_bytes = lq_sc_rd32_le(buf + 64u);
    meta.scratch_bytes    = lq_sc_rd32_le(buf + 68u);
    meta.const_len_vec4   = lq_sc_rd32_le(buf + 72u);
    meta.branchstack      = lq_sc_rd32_le(buf + 76u);
    meta.flags            = lq_sc_rd32_le(buf + 80u);
    meta.ir3_bytes        = lq_sc_rd32_le(buf + 84u);

    const uint32_t stored_crc = lq_sc_rd32_le(buf + 92u);

    if (meta.ir3_bytes < LIUQIN_SC_IR3_INSN_BYTES ||
        meta.ir3_bytes > LIUQIN_SC_IPC_MAX_IR3_BYTES ||
        (meta.ir3_bytes % LIUQIN_SC_IR3_INSN_BYTES) != 0u) {
        return LIUQIN_CACHE_ERR_BOUNDS;
    }

    const size_t expected_total = (size_t)LIUQIN_CACHE_HDR_BYTES + (size_t)meta.ir3_bytes;
    if (buf_len != expected_total) {
        return LIUQIN_CACHE_ERR_BOUNDS;
    }

    /* Verify IEEE 802.3 CRC-32 across header [0..92) + IR3 payload first */
    uint32_t calc_crc = lq_sc_crc32_update(0u, buf, 92u);
    calc_crc = lq_sc_crc32_update(calc_crc, buf + LIUQIN_CACHE_HDR_BYTES, meta.ir3_bytes);
    if (calc_crc != stored_crc) {
        return LIUQIN_CACHE_ERR_BAD_CRC;
    }

    const LiuqinCacheStatus vst = liuqin_cache_validate_meta(&meta);
    if (vst != LIUQIN_CACHE_OK) {
        return vst;
    }

    if (expected_gpu_id != 0u && meta.gpu_id != expected_gpu_id) {
        return LIUQIN_CACHE_ERR_GPU_MISMATCH;
    }
    if (expected_abi_rev != 0u && meta.nir_ir3_abi_rev != expected_abi_rev) {
        return LIUQIN_CACHE_ERR_ABI_MISMATCH;
    }
    if (expected_key && memcmp(buf + 16u, expected_key, 32u) != 0) {
        return LIUQIN_CACHE_ERR_KEY_MISMATCH;
    }

    out_hdr->magic   = magic;
    out_hdr->version = version;
    lq_sc_memcpy(out_hdr->cache_key, buf + 16u, 32u);
    out_hdr->meta    = meta;
    out_hdr->crc32   = stored_crc;
    if (out_ir3_ptr) {
        *out_ir3_ptr = buf + LIUQIN_CACHE_HDR_BYTES;
    }
    return LIUQIN_CACHE_OK;
}

/* -------------------------------------------------------------------------
 * Internal POSIX filesystem, durability, and LRU helpers
 * ------------------------------------------------------------------------- */

static inline uint64_t lq_cache_stat_mtime_ns(const struct stat *st)
{
#if defined(__APPLE__)
    return (uint64_t)st->st_mtimespec.tv_sec * 1000000000ULL +
           (uint64_t)st->st_mtimespec.tv_nsec;
#elif LIUQIN_CACHE_HAVE_POSIX2008_TIME
    return (uint64_t)st->st_mtim.tv_sec * 1000000000ULL +
           (uint64_t)st->st_mtim.tv_nsec;
#else
    return (uint64_t)st->st_mtime * 1000000000ULL;
#endif
}

static inline void lq_cache_touch_file(LiuqinShaderCache *cache, const char *path)
{
#if LIUQIN_CACHE_HAVE_POSIX2008_TIME
    struct timespec now;
    if (clock_gettime(CLOCK_REALTIME, &now) != 0) {
        (void)utimensat(AT_FDCWD, path, NULL, 0);
        return;
    }
    uint64_t ns = (uint64_t)now.tv_sec * 1000000000ULL + (uint64_t)now.tv_nsec;
    if (cache && ns <= cache->last_touch_ns) {
        ns = cache->last_touch_ns + 1000ULL; /* 1 us monotonic step for burst LRU */
    }
    if (cache) {
        cache->last_touch_ns = ns;
    }
    struct timespec tv[2];
    tv[0].tv_sec  = (time_t)(ns / 1000000000ULL);
    tv[0].tv_nsec = (long)(ns % 1000000000ULL);
    tv[1] = tv[0];
    (void)utimensat(AT_FDCWD, path, tv, 0);
#else
    time_t now_s = time(NULL);
    uint64_t ns = (uint64_t)now_s * 1000000000ULL;
    if (cache && ns <= cache->last_touch_ns) {
        ns = cache->last_touch_ns + 1000000000ULL;
        now_s = (time_t)(ns / 1000000000ULL);
    }
    if (cache) {
        cache->last_touch_ns = ns;
    }
    struct utimbuf ub;
    ub.actime  = now_s;
    ub.modtime = now_s;
    (void)utime(path, &ub);
#endif
}

static inline LiuqinCacheStatus lq_cache_mkdir_p(const char *path)
{
    if (!path || path[0] == '\0') {
        return LIUQIN_CACHE_ERR_INVALID_ARG;
    }
    const size_t len = strlen(path);
    if (len >= LIUQIN_CACHE_MAX_PATH) {
        return LIUQIN_CACHE_ERR_TOO_SMALL;
    }

    char tmp[LIUQIN_CACHE_MAX_PATH];
    memcpy(tmp, path, len + 1u);

    for (size_t i = 1u; i < len; ++i) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
                return LIUQIN_CACHE_ERR_IO;
            }
            tmp[i] = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
        return LIUQIN_CACHE_ERR_IO;
    }

    struct stat st;
    if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) {
        return LIUQIN_CACHE_ERR_IO;
    }
    return LIUQIN_CACHE_OK;
}

static inline void lq_cache_fsync_dir(const char *dir_path)
{
    int flags = O_RDONLY;
#ifdef O_DIRECTORY
    flags |= O_DIRECTORY;
#endif
    const int dfd = open(dir_path, flags);
    if (dfd >= 0) {
        (void)fsync(dfd);
        (void)close(dfd);
    }
}

static inline bool lq_cache_write_all_fd(int fd, const uint8_t *buf, size_t len)
{
    size_t off = 0u;
    while (off < len) {
        const ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        off += (size_t)n;
    }
    return true;
}

static inline bool lq_cache_read_exact_fd(int fd, uint8_t *buf, size_t len)
{
    size_t off = 0u;
    while (off < len) {
        const ssize_t n = read(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        off += (size_t)n;
    }
    return true;
}

typedef struct LiuqinCacheScanItem {
    char     path[LIUQIN_CACHE_MAX_PATH];
    uint64_t size_bytes;
    uint64_t mtime_ns;
    bool     is_protected;
} LiuqinCacheScanItem;

static inline int lq_cache_scan_item_cmp(const void *a, const void *b)
{
    const LiuqinCacheScanItem *ia = (const LiuqinCacheScanItem *)a;
    const LiuqinCacheScanItem *ib = (const LiuqinCacheScanItem *)b;
    if (ia->mtime_ns < ib->mtime_ns) {
        return -1;
    }
    if (ia->mtime_ns > ib->mtime_ns) {
        return 1;
    }
    return strcmp(ia->path, ib->path);
}

static inline LiuqinCacheStatus lq_cache_collect_entries(
    const char *root_dir,
    const char *protect_path,
    LiuqinCacheScanItem **out_items,
    size_t *out_count,
    uint64_t *out_total_bytes)
{
    *out_items       = NULL;
    *out_count       = 0u;
    *out_total_bytes = 0ULL;

    DIR *rdir = opendir(root_dir);
    if (!rdir) {
        return LIUQIN_CACHE_ERR_IO;
    }

    LiuqinCacheScanItem *items = NULL;
    size_t count = 0u;
    size_t cap   = 0u;
    uint64_t total_bytes = 0ULL;

    struct dirent *de = NULL;
    while ((de = readdir(rdir)) != NULL) {
        if (!lq_cache_is_lower_hex2(de->d_name)) {
            continue;
        }

        char shard_path[LIUQIN_CACHE_MAX_PATH];
        const int sn = snprintf(shard_path, sizeof(shard_path), "%s/%s", root_dir, de->d_name);
        if (sn < 0 || (size_t)sn >= sizeof(shard_path)) {
            continue;
        }

        struct stat sst;
        if (stat(shard_path, &sst) != 0 || !S_ISDIR(sst.st_mode)) {
            continue;
        }

        DIR *sdir = opendir(shard_path);
        if (!sdir) {
            continue;
        }

        struct dirent *fe = NULL;
        while ((fe = readdir(sdir)) != NULL) {
            if (!lq_cache_has_ir3c_suffix(fe->d_name)) {
                continue;
            }
            char entry_path[LIUQIN_CACHE_MAX_PATH];
            const int en = snprintf(entry_path, sizeof(entry_path), "%s/%s", shard_path, fe->d_name);
            if (en < 0 || (size_t)en >= sizeof(entry_path)) {
                continue;
            }

            struct stat fst;
            if (stat(entry_path, &fst) != 0 || !S_ISREG(fst.st_mode)) {
                continue;
            }

            if (count == cap) {
                const size_t next_cap = (cap == 0u) ? 64u : (cap * 2u);
                LiuqinCacheScanItem *grown =
                    (LiuqinCacheScanItem *)realloc(items, next_cap * sizeof(LiuqinCacheScanItem));
                if (!grown) {
                    closedir(sdir);
                    closedir(rdir);
                    free(items);
                    return LIUQIN_CACHE_ERR_NO_MEM;
                }
                items = grown;
                cap   = next_cap;
            }

            LiuqinCacheScanItem *it = &items[count++];
            memcpy(it->path, entry_path, (size_t)en + 1u);
            it->size_bytes   = (fst.st_size > 0) ? (uint64_t)fst.st_size : 0ULL;
            it->mtime_ns     = lq_cache_stat_mtime_ns(&fst);
            it->is_protected = (protect_path != NULL && strcmp(entry_path, protect_path) == 0);
            total_bytes     += it->size_bytes;
        }
        closedir(sdir);
    }
    closedir(rdir);

    *out_items       = items;
    *out_count       = count;
    *out_total_bytes = total_bytes;
    return LIUQIN_CACHE_OK;
}

/* -------------------------------------------------------------------------
 * Persistent Disk Pipeline Cache Public API
 * ------------------------------------------------------------------------- */

static inline LiuqinCacheStatus liuqin_cache_enforce_quota(
    LiuqinShaderCache *cache,
    const uint8_t *protect_key)
{
    if (!cache || !cache->initialized) {
        return LIUQIN_CACHE_ERR_INVALID_ARG;
    }

    char protect_path[LIUQIN_CACHE_MAX_PATH];
    const char *protect_ptr = NULL;
    if (protect_key) {
        if (liuqin_cache_format_entry_path(cache->root_dir, protect_key,
                                           protect_path, sizeof(protect_path)) == LIUQIN_CACHE_OK) {
            protect_ptr = protect_path;
        }
    }

    LiuqinCacheScanItem *items = NULL;
    size_t count = 0u;
    uint64_t total_bytes = 0ULL;
    const LiuqinCacheStatus st =
        lq_cache_collect_entries(cache->root_dir, protect_ptr, &items, &count, &total_bytes);
    if (st != LIUQIN_CACHE_OK) {
        return st;
    }

    uint64_t remaining_entries = (uint64_t)count;
    if (total_bytes > cache->max_bytes && count > 0u) {
        qsort(items, count, sizeof(LiuqinCacheScanItem), lq_cache_scan_item_cmp);

        /* Pass 1: evict least-recently-used non-protected entries first */
        for (size_t i = 0u; i < count && total_bytes > cache->max_bytes; ++i) {
            if (items[i].is_protected) {
                continue;
            }
            if (unlink(items[i].path) == 0 || errno == ENOENT) {
                total_bytes -= items[i].size_bytes;
                if (remaining_entries > 0u) {
                    --remaining_entries;
                }
                cache->stats.lru_evictions += 1ULL;
                items[i].size_bytes = 0ULL;
            }
        }

        /* Pass 2: if a single entry itself exceeds max_bytes, enforce cap strictly */
        for (size_t i = 0u; i < count && total_bytes > cache->max_bytes; ++i) {
            if (items[i].size_bytes == 0ULL) {
                continue;
            }
            if (unlink(items[i].path) == 0 || errno == ENOENT) {
                total_bytes -= items[i].size_bytes;
                if (remaining_entries > 0u) {
                    --remaining_entries;
                }
                cache->stats.lru_evictions += 1ULL;
            }
        }
    }

    free(items);
    cache->stats.total_bytes = total_bytes;
    cache->stats.entry_count = remaining_entries;
    return LIUQIN_CACHE_OK;
}

static inline LiuqinCacheStatus liuqin_cache_scan_stats(LiuqinShaderCache *cache)
{
    if (!cache || !cache->initialized) {
        return LIUQIN_CACHE_ERR_INVALID_ARG;
    }
    LiuqinCacheScanItem *items = NULL;
    size_t count = 0u;
    uint64_t total_bytes = 0ULL;
    const LiuqinCacheStatus st =
        lq_cache_collect_entries(cache->root_dir, NULL, &items, &count, &total_bytes);
    if (st != LIUQIN_CACHE_OK) {
        return st;
    }
    free(items);
    cache->stats.total_bytes = total_bytes;
    cache->stats.entry_count = (uint64_t)count;
    return LIUQIN_CACHE_OK;
}

static inline LiuqinCacheStatus liuqin_cache_init(
    LiuqinShaderCache *cache,
    const char *root_dir,
    uint32_t expected_gpu_id,
    uint64_t max_bytes)
{
    if (!cache || !root_dir || root_dir[0] == '\0') {
        return LIUQIN_CACHE_ERR_INVALID_ARG;
    }
    lq_sc_memzero(cache, sizeof(*cache));

    size_t len = strlen(root_dir);
    while (len > 1u && root_dir[len - 1u] == '/') {
        --len;
    }
    if (len >= sizeof(cache->root_dir)) {
        return LIUQIN_CACHE_ERR_TOO_SMALL;
    }
    memcpy(cache->root_dir, root_dir, len);
    cache->root_dir[len] = '\0';

    const LiuqinCacheStatus dst = lq_cache_mkdir_p(cache->root_dir);
    if (dst != LIUQIN_CACHE_OK) {
        return dst;
    }

    cache->expected_gpu_id = (expected_gpu_id != 0u) ? expected_gpu_id : LIUQIN_CACHE_GPU_ID_ADRENO730;
    cache->max_bytes       = (max_bytes != 0ULL) ? max_bytes : LIUQIN_CACHE_DEFAULT_MAX_BYTES;
    cache->initialized     = true;

    (void)liuqin_cache_scan_stats(cache);
    return LIUQIN_CACHE_OK;
}

static inline LiuqinCacheStatus liuqin_cache_get(
    LiuqinShaderCache *cache,
    const uint8_t cache_key[32],
    uint32_t expected_abi_rev,
    LiuqinCacheMetadata *out_meta,
    uint8_t **out_ir3_alloc,
    size_t *out_ir3_len)
{
    if (!cache || !cache->initialized || !cache_key || !out_meta || !out_ir3_alloc || !out_ir3_len) {
        return LIUQIN_CACHE_ERR_INVALID_ARG;
    }
    lq_sc_memzero(out_meta, sizeof(*out_meta));
    *out_ir3_alloc = NULL;
    *out_ir3_len   = 0u;

    char path[LIUQIN_CACHE_MAX_PATH];
    const LiuqinCacheStatus pst =
        liuqin_cache_format_entry_path(cache->root_dir, cache_key, path, sizeof(path));
    if (pst != LIUQIN_CACHE_OK) {
        return pst;
    }

    int oflags = O_RDONLY;
#ifdef O_NOFOLLOW
    oflags |= O_NOFOLLOW;
#endif
    const int fd = open(path, oflags);
    if (fd < 0) {
        if (errno == ENOENT) {
            cache->stats.misses += 1ULL;
            return LIUQIN_CACHE_MISS;
        }
        /* Reject symlink / permission anomaly via self-eviction attempt */
        if (errno == ELOOP) {
            (void)unlink(path);
            cache->stats.self_evictions += 1ULL;
            cache->stats.misses += 1ULL;
            return LIUQIN_CACHE_ERR_BAD_META;
        }
        cache->stats.misses += 1ULL;
        return LIUQIN_CACHE_ERR_IO;
    }

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        (void)close(fd);
        (void)unlink(path);
        cache->stats.self_evictions += 1ULL;
        cache->stats.misses += 1ULL;
        return LIUQIN_CACHE_ERR_BAD_META;
    }

    const uint64_t max_file_size =
        (uint64_t)LIUQIN_CACHE_HDR_BYTES + (uint64_t)LIUQIN_SC_IPC_MAX_IR3_BYTES;
    if (st.st_size < (off_t)LIUQIN_CACHE_HDR_BYTES || (uint64_t)st.st_size > max_file_size) {
        (void)close(fd);
        (void)unlink(path);
        cache->stats.self_evictions += 1ULL;
        cache->stats.misses += 1ULL;
        return LIUQIN_CACHE_ERR_BOUNDS;
    }

    const size_t fsize = (size_t)st.st_size;
    uint8_t *raw = (uint8_t *)malloc(fsize);
    if (!raw) {
        (void)close(fd);
        return LIUQIN_CACHE_ERR_NO_MEM;
    }

    const bool read_ok = lq_cache_read_exact_fd(fd, raw, fsize);
    (void)close(fd);
    if (!read_ok) {
        free(raw);
        (void)unlink(path);
        cache->stats.self_evictions += 1ULL;
        cache->stats.misses += 1ULL;
        return LIUQIN_CACHE_ERR_IO;
    }

    LiuqinCacheEnvelopeHeader hdr;
    const uint8_t *ir3_ptr = NULL;
    const LiuqinCacheStatus dst = liuqin_cache_decode_envelope(
        raw, fsize, cache_key, cache->expected_gpu_id, expected_abi_rev, &hdr, &ir3_ptr);
    if (dst != LIUQIN_CACHE_OK) {
        free(raw);
        (void)unlink(path);
        cache->stats.self_evictions += 1ULL;
        cache->stats.misses += 1ULL;
        return dst;
    }

    uint8_t *ir3_copy = (uint8_t *)malloc(hdr.meta.ir3_bytes);
    if (!ir3_copy) {
        free(raw);
        return LIUQIN_CACHE_ERR_NO_MEM;
    }
    memcpy(ir3_copy, ir3_ptr, hdr.meta.ir3_bytes);
    free(raw);

    /* Update mtime/atime so hot entries survive LRU eviction */
    lq_cache_touch_file(cache, path);

    *out_meta      = hdr.meta;
    *out_ir3_alloc = ir3_copy;
    *out_ir3_len   = hdr.meta.ir3_bytes;
    cache->stats.hits += 1ULL;
    return LIUQIN_CACHE_OK;
}

static inline LiuqinCacheStatus liuqin_cache_put(
    LiuqinShaderCache *cache,
    const uint8_t cache_key[32],
    const LiuqinCacheMetadata *meta,
    const uint8_t *ir3_binary)
{
    if (!cache || !cache->initialized || !cache_key || !meta || !ir3_binary) {
        return LIUQIN_CACHE_ERR_INVALID_ARG;
    }
    if (meta->gpu_id != cache->expected_gpu_id) {
        return LIUQIN_CACHE_ERR_GPU_MISMATCH;
    }
    const LiuqinCacheStatus vst = liuqin_cache_validate_meta(meta);
    if (vst != LIUQIN_CACHE_OK) {
        return vst;
    }

    char shard_dir[LIUQIN_CACHE_MAX_PATH];
    char final_path[LIUQIN_CACHE_MAX_PATH];
    LiuqinCacheStatus st =
        liuqin_cache_format_shard_dir(cache->root_dir, cache_key, shard_dir, sizeof(shard_dir));
    if (st != LIUQIN_CACHE_OK) {
        return st;
    }
    st = liuqin_cache_format_entry_path(cache->root_dir, cache_key, final_path, sizeof(final_path));
    if (st != LIUQIN_CACHE_OK) {
        return st;
    }
    if (mkdir(shard_dir, 0755) != 0 && errno != EEXIST) {
        return LIUQIN_CACHE_ERR_IO;
    }

    const size_t total = (size_t)LIUQIN_CACHE_HDR_BYTES + (size_t)meta->ir3_bytes;
    uint8_t *env = (uint8_t *)malloc(total);
    if (!env) {
        return LIUQIN_CACHE_ERR_NO_MEM;
    }

    size_t env_len = 0u;
    st = liuqin_cache_encode_envelope(cache_key, meta, ir3_binary, env, total, &env_len);
    if (st != LIUQIN_CACHE_OK) {
        free(env);
        return st;
    }

    char hex[65];
    liuqin_cache_key_to_hex(cache_key, hex);
    char tmp_path[LIUQIN_CACHE_MAX_PATH];
    cache->temp_seq += 1ULL;
    const int tn = snprintf(tmp_path, sizeof(tmp_path), "%s/.tmp.%s.%ld.%llu",
                            shard_dir, hex, (long)getpid(),
                            (unsigned long long)cache->temp_seq);
    if (tn < 0 || (size_t)tn >= sizeof(tmp_path)) {
        free(env);
        return LIUQIN_CACHE_ERR_TOO_SMALL;
    }

    const int fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0) {
        free(env);
        return LIUQIN_CACHE_ERR_IO;
    }

    const bool wrote = lq_cache_write_all_fd(fd, env, env_len);
    free(env);
    if (!wrote) {
        (void)close(fd);
        (void)unlink(tmp_path);
        return LIUQIN_CACHE_ERR_IO;
    }

    if (fsync(fd) != 0) {
        (void)close(fd);
        (void)unlink(tmp_path);
        return LIUQIN_CACHE_ERR_IO;
    }
    if (close(fd) != 0) {
        (void)unlink(tmp_path);
        return LIUQIN_CACHE_ERR_IO;
    }

    /* Stamp monotonic mtime prior to atomic publish */
    lq_cache_touch_file(cache, tmp_path);

    if (rename(tmp_path, final_path) != 0) {
        (void)unlink(tmp_path);
        return LIUQIN_CACHE_ERR_IO;
    }
    lq_cache_fsync_dir(shard_dir);

    cache->stats.puts += 1ULL;
    (void)liuqin_cache_enforce_quota(cache, cache_key);
    return LIUQIN_CACHE_OK;
}

static inline LiuqinCacheStatus liuqin_cache_delete(
    LiuqinShaderCache *cache,
    const uint8_t cache_key[32])
{
    if (!cache || !cache->initialized || !cache_key) {
        return LIUQIN_CACHE_ERR_INVALID_ARG;
    }
    char path[LIUQIN_CACHE_MAX_PATH];
    const LiuqinCacheStatus pst =
        liuqin_cache_format_entry_path(cache->root_dir, cache_key, path, sizeof(path));
    if (pst != LIUQIN_CACHE_OK) {
        return pst;
    }
    if (unlink(path) != 0) {
        if (errno == ENOENT) {
            return LIUQIN_CACHE_MISS;
        }
        return LIUQIN_CACHE_ERR_IO;
    }
    (void)liuqin_cache_scan_stats(cache);
    return LIUQIN_CACHE_OK;
}

#ifdef __cplusplus
}
#endif

#endif /* LIUQIN_SHADER_CACHE_H */
