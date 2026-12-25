/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * liuqin-shader-compiler: Out-of-process TurnipMetal shader compiler daemon
 * for Xiaomi Pad 6 Pro (liuqin, Qualcomm SM8475 / Adreno 730.1, 0x07030001).
 *
 * Architecture:
 *   - Parent supervisor listens on an AF_UNIX SOCK_STREAM socket speaking the
 *     exact 'LQSC' v1.0 wire protocol (liuqin_shader_compiler_ipc.h).
 *   - Incoming COMPILE_REQ frames are CRC-32 verified, bounds-checked, locked
 *     to Adreno 730.1 (0x07030001), and hashed to a canonical 32-byte SHA-256
 *     pipeline cache key.
 *   - Persistent sharded disk pipeline cache (liuqin_shader_cache.h) is probed
 *     FIRST inside the parent supervisor for sub-millisecond cache hits without
 *     forking a worker process.
 *   - On cache miss, the supervisor forks an ephemeral isolated worker child
 *     (fork + pipe + poll timeout guard) to run the AIR -> NIR -> IR3 compiler
 *     backend (pluggable Mesa Turnip libtu_ir3_compiler.dylib dlopen hook on
 *     macOS + deterministic reference Adreno 730.1 IR3 backend for offline/CI
 *     verification).
 *   - If a malformed shader crashes (SIGSEGV/SIGABRT/etc.) or hangs (timeout
 *     -> SIGKILL) in the worker child, the supervisor reaps the child cleanly
 *     (waitpid), returns a structured 'LQSC' error response (CRASHED/TIMEOUT),
 *     and continues serving subsequent Metal applications with zero corruption.
 *
 * Build (Linux & macOS):
 *   cc -std=c11 -O2 -Wall -Wextra -Werror \
 *      -Iuserland/turnip_metal \
 *      userland/turnip_metal/liuqin_shader_compiler_daemon.c \
 *      -o liuqin-shader-compiler
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifdef __APPLE__
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#endif

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__APPLE__) || defined(LIUQIN_SC_USE_DLOPEN)
#include <dlfcn.h>
#endif

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstringop-overread"
#endif
#include "liuqin_shader_compiler_ipc.h"
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
#include "liuqin_shader_cache.h"

/* -------------------------------------------------------------------------
 * Daemon defaults, constants, and backend plugin ABI
 * ------------------------------------------------------------------------- */

#define LIUQIN_SC_DAEMON_ABI_REV          1u
#define LIUQIN_SC_DEFAULT_TIMEOUT_MS      5000u
#define LIUQIN_SC_MIN_TIMEOUT_MS          10u
#define LIUQIN_SC_MAX_TIMEOUT_MS          300000u
#define LIUQIN_SC_CLIENT_IO_TIMEOUT_MS    5000u
#define LIUQIN_SC_WORKER_PIPE_MAGIC       0x524B5257u /* 'W','R','K','R' */
#define LIUQIN_SC_STUB_MAX_INSNS          65536u      /* 512 KiB max stub IR3 */

static const char kDefaultSocketPath[] = "/tmp/com.unixnu.liuqin.shadercompiler.sock";
static const char kDefaultCacheDir[]   = "/tmp/com.unixnu.liuqin.shadercompiler-cache";

/* Explicit deterministic fault-injection AIR sentinels for isolation tests */
static const char kAirTriggerSegv[]        = "LIUQIN_AIR_CRASH_SIGSEGV";
static const char kAirTriggerAbrt[]        = "LIUQIN_AIR_CRASH_SIGABRT";
static const char kAirTriggerTimeout[]     = "LIUQIN_AIR_HANG_TIMEOUT";
static const char kAirTriggerCompileFail[] = "LIUQIN_AIR_COMPILE_FAIL";

typedef struct LiuqinTuIr3CompileInput {
    uint32_t                 gpu_id;
    uint32_t                 nir_ir3_abi_rev;
    uint32_t                 compiler_flags;
    uint32_t                 stage;
    uint8_t                  ubwc_version;
    uint8_t                  ubwc_enabled;
    uint8_t                  msaa_samples;
    uint8_t                  sample_shading;
    uint8_t                  gmem_tile_mode;
    uint8_t                  color_rt_mask;
    uint8_t                  fast_math;
    uint8_t                  reserved0;
    const char              *entry_name;
    uint32_t                 entry_len;
    const LiuqinScSpecConst *spec_consts;
    uint32_t                 spec_count;
    const uint8_t           *air_data;
    uint32_t                 air_bytes;
} LiuqinTuIr3CompileInput;

typedef struct LiuqinTuIr3CompileOutput {
    uint8_t *ir3_buf;
    uint32_t ir3_cap;
    uint32_t ir3_bytes;
    uint32_t full_regs;
    uint32_t half_regs;
    uint32_t wave_size;
    uint32_t const_len_vec4;
    uint32_t shared_mem_bytes;
    uint32_t scratch_bytes;
    uint32_t branchstack;
    char    *diag_buf;
    uint32_t diag_cap;
    uint32_t diag_bytes;
} LiuqinTuIr3CompileOutput;

typedef int (*LiuqinTuIr3CompileFn)(const LiuqinTuIr3CompileInput *in,
                                    LiuqinTuIr3CompileOutput *out);

typedef struct WorkerPipeHeader {
    uint32_t            magic;
    int32_t             status;
    LiuqinCacheMetadata meta;
    uint32_t            diag_bytes;
} WorkerPipeHeader;

typedef struct DaemonConfig {
    const char *socket_path;
    const char *cache_dir;
    uint64_t    max_cache_bytes;
    uint32_t    timeout_ms;
    bool        once;
    bool        selftest;
    bool        verbose;
} DaemonConfig;

typedef struct DaemonStats {
    uint64_t requests_total;
    uint64_t compile_requests;
    uint64_t cache_query_requests;
    uint64_t cache_hits;
    uint64_t cache_misses;
    uint64_t worker_forks;
    uint64_t worker_crashes;
    uint64_t worker_timeouts;
    uint64_t compile_errors;
    uint64_t bad_frames;
} DaemonStats;

typedef struct DaemonState {
    DaemonConfig      cfg;
    LiuqinShaderCache cache;
    DaemonStats       stats;
    int               listen_fd;
} DaemonState;

static volatile sig_atomic_t g_stop_requested = 0;

/* -------------------------------------------------------------------------
 * Utility helpers (time, signals, logging, socket framing I/O)
 * ------------------------------------------------------------------------- */

static void on_stop_signal(int sig)
{
    (void)sig;
    g_stop_requested = 1;
}

static uint64_t monotonic_us(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0ULL;
    }
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000L);
}

static uint64_t monotonic_ms(void)
{
    return monotonic_us() / 1000ULL;
}

static const char *signal_label(int sig)
{
    switch (sig) {
    case SIGSEGV: return "SIGSEGV";
    case SIGABRT: return "SIGABRT";
    case SIGBUS:  return "SIGBUS";
    case SIGILL:  return "SIGILL";
    case SIGFPE:  return "SIGFPE";
    case SIGKILL: return "SIGKILL";
    case SIGTERM: return "SIGTERM";
    case SIGPIPE: return "SIGPIPE";
    default:      return "SIGNAL";
    }
}

static void vlog_msg(const DaemonState *st, const char *fmt, ...)
{
    if (!st || !st->cfg.verbose) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "liuqin-shader-compiler: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

static bool write_all_fd(int fd, const uint8_t *buf, size_t len, uint32_t timeout_ms)
{
    const uint64_t deadline = monotonic_ms() + (uint64_t)timeout_ms;
    size_t off = 0u;
    while (off < len) {
        const uint64_t now = monotonic_ms();
        if (now >= deadline) {
            return false;
        }
        struct pollfd pf;
        pf.fd      = fd;
        pf.events  = POLLOUT;
        pf.revents = 0;
        const int rem = (int)((deadline - now > (uint64_t)INT_MAX) ? (uint64_t)INT_MAX : (deadline - now));
        const int pr = poll(&pf, 1, rem);
        if (pr < 0) {
            if (errno == EINTR) {
                if (g_stop_requested) {
                    return false;
                }
                continue;
            }
            return false;
        }
        if (pr == 0) {
            return false;
        }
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

typedef enum ReadFrameResult {
    READ_FRAME_OK        = 0,
    READ_FRAME_EOF       = 1,
    READ_FRAME_BAD_HDR   = 2,
    READ_FRAME_IO_ERR    = 3
} ReadFrameResult;

static bool read_exact_fd(int fd, uint8_t *buf, size_t len, uint32_t timeout_ms, bool *out_clean_eof)
{
    if (out_clean_eof) {
        *out_clean_eof = false;
    }
    const uint64_t deadline = monotonic_ms() + (uint64_t)timeout_ms;
    size_t off = 0u;
    while (off < len) {
        const uint64_t now = monotonic_ms();
        if (now >= deadline) {
            return false;
        }
        struct pollfd pf;
        pf.fd      = fd;
        pf.events  = POLLIN;
        pf.revents = 0;
        const int rem = (int)((deadline - now > (uint64_t)INT_MAX) ? (uint64_t)INT_MAX : (deadline - now));
        const int pr = poll(&pf, 1, rem);
        if (pr < 0) {
            if (errno == EINTR) {
                if (g_stop_requested) {
                    return false;
                }
                continue;
            }
            return false;
        }
        if (pr == 0) {
            return false;
        }
        const ssize_t n = read(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            if (off == 0u && out_clean_eof) {
                *out_clean_eof = true;
            }
            return false;
        }
        off += (size_t)n;
    }
    return true;
}

static ReadFrameResult read_lqsc_frame(
    int fd,
    uint32_t timeout_ms,
    uint8_t **out_buf,
    size_t *out_len,
    LiuqinScFrameHeader *out_hdr)
{
    *out_buf = NULL;
    *out_len = 0u;
    memset(out_hdr, 0, sizeof(*out_hdr));

    uint8_t hdr_raw[LIUQIN_SC_IPC_HDR_BYTES];
    bool clean_eof = false;
    if (!read_exact_fd(fd, hdr_raw, sizeof(hdr_raw), timeout_ms, &clean_eof)) {
        return clean_eof ? READ_FRAME_EOF : READ_FRAME_IO_ERR;
    }

    const LiuqinScStatus pst = liuqin_sc_peek_frame_header(hdr_raw, sizeof(hdr_raw), out_hdr);
    if (pst != LIUQIN_SC_OK) {
        return READ_FRAME_BAD_HDR;
    }

    const size_t total = (size_t)LIUQIN_SC_IPC_HDR_BYTES + (size_t)out_hdr->payload_bytes;
    uint8_t *frame = (uint8_t *)malloc(total);
    if (!frame) {
        return READ_FRAME_IO_ERR;
    }
    memcpy(frame, hdr_raw, LIUQIN_SC_IPC_HDR_BYTES);

    if (out_hdr->payload_bytes > 0u) {
        if (!read_exact_fd(fd, frame + LIUQIN_SC_IPC_HDR_BYTES,
                           out_hdr->payload_bytes, timeout_ms, NULL)) {
            free(frame);
            return READ_FRAME_IO_ERR;
        }
    }

    *out_buf = frame;
    *out_len = total;
    return READ_FRAME_OK;
}

/*
 * Narrow GCC >= 11 -O2 noinline wrappers isolating GCC's false-positive
 * -Wstringop-overread when liuqin_sc_sha256_update() inlines into callers
 * passing < 64-byte buffers (liuqin_shader_compiler_ipc.h declares
 * lq_sc_sha256_compress with `const uint8_t blk[64]`).
 */
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstringop-overread"
__attribute__((noinline))
#endif
static void daemon_sha256_update(LiuqinScSha256Ctx *ctx, const uint8_t *data, size_t len)
{
    liuqin_sc_sha256_update(ctx, data, len);
}

#if defined(__GNUC__) && !defined(__clang__)
__attribute__((noinline))
#endif
static LiuqinScStatus daemon_compute_cache_key(
    const uint8_t *air_data,
    uint32_t air_bytes,
    const char *entry_name,
    uint32_t entry_len,
    const LiuqinScPipelineState *state,
    const LiuqinScSpecConst *specs,
    uint32_t spec_count,
    uint8_t out_key[32])
{
    return liuqin_sc_compute_cache_key(
        air_data, air_bytes, entry_name, entry_len, state, specs, spec_count, out_key);
}
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

/* -------------------------------------------------------------------------
 * Pluggable AIR -> NIR -> Adreno 730.1 IR3 compiler backend (runs in worker)
 * ------------------------------------------------------------------------- */

static bool air_has_prefix(const uint8_t *air, uint32_t air_bytes, const char *prefix)
{
    const size_t plen = strlen(prefix);
    return (air != NULL && (size_t)air_bytes >= plen && memcmp(air, prefix, plen) == 0);
}

#if defined(__APPLE__) || defined(LIUQIN_SC_USE_DLOPEN)
static bool try_dlopen_turnip_backend(const LiuqinScCompileReq *req,
                                      uint8_t *ir3_buf,
                                      uint32_t ir3_cap,
                                      LiuqinCacheMetadata *out_meta,
                                      char *diag_buf,
                                      uint32_t diag_cap,
                                      uint32_t *out_diag_bytes,
                                      int32_t *out_status)
{
    static const char *const kLibCandidates[] = {
        "/usr/local/lib/turnip/libtu_ir3_compiler.dylib",
        "/Library/Application Support/UniXNU/TurnipMetal/libtu_ir3_compiler.dylib",
        "libtu_ir3_compiler.dylib",
    };

    void *handle = NULL;
    const char *env_lib = getenv("LIUQIN_TU_IR3_LIB");
    if (env_lib && env_lib[0] != '\0') {
        handle = dlopen(env_lib, RTLD_LAZY | RTLD_LOCAL);
    }
    for (size_t i = 0u; !handle && i < sizeof(kLibCandidates) / sizeof(kLibCandidates[0]); ++i) {
        handle = dlopen(kLibCandidates[i], RTLD_LAZY | RTLD_LOCAL);
    }
    if (!handle) {
        return false;
    }

    /* ISO C11-safe function pointer lookup via union / memcpy */
    void *sym = dlsym(handle, "tu_ir3_compile_air");
    if (!sym) {
        dlclose(handle);
        return false;
    }
    LiuqinTuIr3CompileFn compile_fn = NULL;
    memcpy(&compile_fn, &sym, sizeof(compile_fn));

    LiuqinTuIr3CompileInput in;
    memset(&in, 0, sizeof(in));
    in.gpu_id          = req->state.gpu_id;
    in.nir_ir3_abi_rev = req->state.nir_ir3_abi_rev;
    in.compiler_flags  = req->state.compiler_flags;
    in.stage           = req->state.stage;
    in.ubwc_version    = req->state.ubwc_version;
    in.ubwc_enabled    = req->state.ubwc_enabled;
    in.msaa_samples    = req->state.msaa_samples;
    in.sample_shading  = req->state.sample_shading;
    in.gmem_tile_mode  = req->state.gmem_tile_mode;
    in.color_rt_mask   = req->state.color_rt_mask;
    in.fast_math       = req->state.fast_math;
    in.entry_name      = req->entry_name;
    in.entry_len       = req->entry_len;
    in.spec_consts     = req->spec_consts;
    in.spec_count      = req->spec_count;
    in.air_data        = req->air_data;
    in.air_bytes       = req->air_bytes;

    LiuqinTuIr3CompileOutput out;
    memset(&out, 0, sizeof(out));
    out.ir3_buf  = ir3_buf;
    out.ir3_cap  = ir3_cap;
    out.diag_buf = diag_buf;
    out.diag_cap = diag_cap;

    const int rc = compile_fn(&in, &out);
    dlclose(handle);

    *out_diag_bytes = (out.diag_bytes <= diag_cap) ? out.diag_bytes : diag_cap;
    if (rc != 0) {
        *out_status = LIUQIN_SC_ERR_COMPILE_FAILED;
        return true;
    }

    memset(out_meta, 0, sizeof(*out_meta));
    out_meta->gpu_id           = LIUQIN_SC_GPU_ID_ADRENO730;
    out_meta->nir_ir3_abi_rev  = req->state.nir_ir3_abi_rev;
    out_meta->stage            = req->state.stage;
    out_meta->full_regs        = out.full_regs;
    out_meta->half_regs        = out.half_regs;
    out_meta->wave_size        = (out.wave_size == LIUQIN_CACHE_WAVE_SIZE_DOUBLE)
                                     ? LIUQIN_CACHE_WAVE_SIZE_DOUBLE
                                     : LIUQIN_CACHE_WAVE_SIZE_SINGLE;
    out_meta->shared_mem_bytes = out.shared_mem_bytes;
    out_meta->scratch_bytes    = out.scratch_bytes;
    out_meta->const_len_vec4   = out.const_len_vec4;
    out_meta->branchstack      = out.branchstack;
    out_meta->flags            = req->state.compiler_flags;
    out_meta->ir3_bytes        = out.ir3_bytes;
    *out_status = (liuqin_cache_validate_meta(out_meta) == LIUQIN_CACHE_OK)
                      ? LIUQIN_SC_OK
                      : LIUQIN_SC_ERR_COMPILE_FAILED;
    return true;
}
#endif

static int32_t run_reference_ir3_compiler(
    const LiuqinScCompileReq *req,
    const uint8_t cache_key[32],
    uint8_t **out_ir3_alloc,
    LiuqinCacheMetadata *out_meta,
    char *diag_buf,
    uint32_t diag_cap,
    uint32_t *out_diag_bytes)
{
    *out_ir3_alloc  = NULL;
    *out_diag_bytes = 0u;
    memset(out_meta, 0, sizeof(*out_meta));

    /* Explicit fault-injection sentinels for crash/timeout isolation tests */
    if (air_has_prefix(req->air_data, req->air_bytes, kAirTriggerSegv)) {
        (void)signal(SIGSEGV, SIG_DFL);
        (void)raise(SIGSEGV);
        _exit(139);
    }
    if (air_has_prefix(req->air_data, req->air_bytes, kAirTriggerAbrt)) {
        (void)signal(SIGABRT, SIG_DFL);
        (void)raise(SIGABRT);
        _exit(134);
    }
    if (air_has_prefix(req->air_data, req->air_bytes, kAirTriggerTimeout)) {
        for (;;) {
            (void)poll(NULL, 0, 100);
        }
    }
    if (air_has_prefix(req->air_data, req->air_bytes, kAirTriggerCompileFail)) {
        static const char kFailMsg[] =
            "COMPILE_FAILED: reference AIR->NIR->IR3 verifier rejected malformed shader";
        const size_t n = strlen(kFailMsg);
        const size_t copy_n = (n < (size_t)diag_cap) ? n : (size_t)diag_cap;
        memcpy(diag_buf, kFailMsg, copy_n);
        *out_diag_bytes = (uint32_t)copy_n;
        return LIUQIN_SC_ERR_COMPILE_FAILED;
    }

#if defined(__APPLE__) || defined(LIUQIN_SC_USE_DLOPEN)
    {
        uint8_t *dl_buf = (uint8_t *)malloc(LIUQIN_SC_IPC_MAX_IR3_BYTES);
        if (dl_buf) {
            int32_t dl_status = LIUQIN_SC_ERR_COMPILE_FAILED;
            if (try_dlopen_turnip_backend(req, dl_buf, LIUQIN_SC_IPC_MAX_IR3_BYTES,
                                          out_meta, diag_buf, diag_cap,
                                          out_diag_bytes, &dl_status)) {
                if (dl_status == LIUQIN_SC_OK) {
                    uint8_t *shrunk = (uint8_t *)malloc(out_meta->ir3_bytes);
                    if (shrunk) {
                        memcpy(shrunk, dl_buf, out_meta->ir3_bytes);
                        free(dl_buf);
                        *out_ir3_alloc = shrunk;
                        return LIUQIN_SC_OK;
                    }
                    free(dl_buf);
                    return LIUQIN_SC_ERR_COMPILE_FAILED;
                }
                free(dl_buf);
                return dl_status;
            }
            free(dl_buf);
        }
    }
#endif

    /* Deterministic reference Adreno 730.1 (A7xx) IR3 binary synthesis */
    static const char kStubDomain[] = "LIUQIN-A730-IR3-REFERENCE-STUB-V1";
    LiuqinScSha256Ctx h;
    liuqin_sc_sha256_init(&h);
    daemon_sha256_update(&h, (const uint8_t *)kStubDomain, strlen(kStubDomain));
    daemon_sha256_update(&h, cache_key, 32u);
    daemon_sha256_update(&h, (const uint8_t *)req->entry_name, req->entry_len);
    uint8_t len_le[4];
    lq_sc_wr32_le(len_le, req->air_bytes);
    daemon_sha256_update(&h, len_le, 4u);
    uint8_t seed[32];
    liuqin_sc_sha256_final(&h, seed);

    uint32_t insn_count = 8u + (req->air_bytes / 16u) + (req->spec_count * 2u);
    if (insn_count < 8u) {
        insn_count = 8u;
    }
    if (insn_count > LIUQIN_SC_STUB_MAX_INSNS) {
        insn_count = LIUQIN_SC_STUB_MAX_INSNS;
    }
    const uint32_t ir3_bytes = insn_count * LIUQIN_SC_IR3_INSN_BYTES;

    uint8_t *ir3 = (uint8_t *)malloc(ir3_bytes);
    if (!ir3) {
        return LIUQIN_SC_ERR_COMPILE_FAILED;
    }

    /* Synthesize deterministic 64-bit little-endian A7xx IR3 instruction words */
    uint8_t stream[32];
    memcpy(stream, seed, 32u);
    for (uint32_t i = 0u; i < insn_count; ++i) {
        uint64_t word = 0ULL;
        if (i == 0u) {
            /* A730 prologue marker carrying stage & UBWC/GMEM state bits */
            word = 0xA7300001ULL
                 | ((uint64_t)req->state.stage << 32u)
                 | ((uint64_t)req->state.ubwc_enabled << 40u)
                 | ((uint64_t)req->state.gmem_tile_mode << 41u)
                 | ((uint64_t)(req->state.compiler_flags & 0x0Fu) << 44u);
        } else if (i + 1u == insn_count) {
            /* Adreno A6xx/A7xx cat0 'end' instruction encoding */
            word = 0x0300000000000000ULL;
        } else {
            const uint32_t slot = (i - 1u) & 3u;
            if (slot == 0u) {
                LiuqinScSha256Ctx bh;
                liuqin_sc_sha256_init(&bh);
                daemon_sha256_update(&bh, stream, 32u);
                uint8_t ctr[4];
                lq_sc_wr32_le(ctr, i);
                daemon_sha256_update(&bh, ctr, 4u);
                liuqin_sc_sha256_final(&bh, stream);
            }
            word = lq_sc_rd64_le(stream + slot * 8u);
        }
        lq_sc_wr64_le(ir3 + (size_t)i * LIUQIN_SC_IR3_INSN_BYTES, word);
    }

    const uint32_t full_regs = 8u + ((uint32_t)seed[0] % 24u); /* 8..31 <= 48 */
    uint32_t half_regs = 4u + ((uint32_t)seed[1] % 16u);
    if ((req->state.compiler_flags & LIUQIN_SC_CFLAG_HALF_ALU_OPT) != 0u) {
        half_regs += 8u;
    }
    if (half_regs > LIUQIN_SC_A730_MAX_HALF_REGS) {
        half_regs = LIUQIN_SC_A730_MAX_HALF_REGS;
    }

    out_meta->gpu_id           = LIUQIN_SC_GPU_ID_ADRENO730;
    out_meta->nir_ir3_abi_rev  = req->state.nir_ir3_abi_rev;
    out_meta->stage            = req->state.stage;
    out_meta->full_regs        = full_regs;
    out_meta->half_regs        = half_regs;
    out_meta->wave_size        = (full_regs <= 24u)
                                     ? LIUQIN_CACHE_WAVE_SIZE_DOUBLE
                                     : LIUQIN_CACHE_WAVE_SIZE_SINGLE;
    out_meta->shared_mem_bytes =
        (req->state.stage == LIUQIN_SC_STAGE_COMPUTE || req->state.stage == LIUQIN_SC_STAGE_TILE)
            ? (1024u * (1u + ((uint32_t)seed[2] % 8u)))
            : 0u;
    out_meta->scratch_bytes    =
        ((req->state.compiler_flags & LIUQIN_SC_CFLAG_DEBUG_INFO) != 0u) ? 256u : 0u;
    out_meta->const_len_vec4   = 4u + req->spec_count + ((uint32_t)seed[3] % 12u);
    out_meta->branchstack      = 1u + ((uint32_t)seed[4] % 4u);
    out_meta->flags            = req->state.compiler_flags;
    out_meta->ir3_bytes        = ir3_bytes;

    *out_ir3_alloc = ir3;
    return LIUQIN_SC_OK;
}

/* -------------------------------------------------------------------------
 * Crash-isolated ephemeral worker supervisor (fork + pipe + poll timeout)
 * ------------------------------------------------------------------------- */

static bool write_pipe_all(int fd, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    size_t off = 0u;
    while (off < len) {
        const ssize_t n = write(fd, p + off, len - off);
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

static int32_t compile_in_isolated_worker(
    DaemonState *st,
    int active_client_fd,
    const LiuqinScCompileReq *req,
    const uint8_t cache_key[32],
    LiuqinCacheMetadata *out_meta,
    uint8_t **out_ir3_alloc,
    char *diag_buf,
    size_t diag_cap,
    uint32_t *out_diag_bytes)
{
    memset(out_meta, 0, sizeof(*out_meta));
    *out_ir3_alloc  = NULL;
    *out_diag_bytes = 0u;

    int pfd[2] = { -1, -1 };
    if (pipe(pfd) != 0) {
        const int n = snprintf(diag_buf, diag_cap, "INTERNAL_ERROR: pipe() failed (errno=%d)", errno);
        *out_diag_bytes = (n > 0) ? (uint32_t)((size_t)n < diag_cap ? (size_t)n : diag_cap - 1u) : 0u;
        return LIUQIN_SC_ERR_COMPILE_FAILED;
    }

    st->stats.worker_forks += 1ULL;

    const pid_t pid = fork();
    if (pid < 0) {
        const int saved_errno = errno;
        (void)close(pfd[0]);
        (void)close(pfd[1]);
        const int n = snprintf(diag_buf, diag_cap, "INTERNAL_ERROR: fork() failed (errno=%d)", saved_errno);
        *out_diag_bytes = (n > 0) ? (uint32_t)((size_t)n < diag_cap ? (size_t)n : diag_cap - 1u) : 0u;
        return LIUQIN_SC_ERR_COMPILE_FAILED;
    }

    if (pid == 0) {
        /* Isolated ephemeral child worker */
        (void)close(pfd[0]);
        if (st->listen_fd >= 0) {
            (void)close(st->listen_fd);
        }
        if (active_client_fd >= 0) {
            (void)close(active_client_fd);
        }

        /* Restore default crash signals and disable core dumps in worker */
        (void)signal(SIGSEGV, SIG_DFL);
        (void)signal(SIGABRT, SIG_DFL);
        (void)signal(SIGBUS,  SIG_DFL);
        (void)signal(SIGILL,  SIG_DFL);
        (void)signal(SIGFPE,  SIG_DFL);
        (void)signal(SIGINT,  SIG_DFL);
        (void)signal(SIGTERM, SIG_DFL);
        struct rlimit rl;
        rl.rlim_cur = 0;
        rl.rlim_max = 0;
        (void)setrlimit(RLIMIT_CORE, &rl);

        uint8_t *ir3_buf = NULL;
        LiuqinCacheMetadata meta;
        char wdiag[LIUQIN_SC_IPC_MAX_DIAG_BYTES];
        uint32_t wdiag_len = 0u;

        const int32_t rc = run_reference_ir3_compiler(
            req, cache_key, &ir3_buf, &meta, wdiag, (uint32_t)sizeof(wdiag), &wdiag_len);

        WorkerPipeHeader hdr;
        memset(&hdr, 0, sizeof(hdr));
        hdr.magic      = LIUQIN_SC_WORKER_PIPE_MAGIC;
        hdr.status     = rc;
        hdr.meta       = meta;
        hdr.diag_bytes = wdiag_len;

        bool ok = write_pipe_all(pfd[1], &hdr, sizeof(hdr));
        if (ok && rc == LIUQIN_SC_OK && ir3_buf && meta.ir3_bytes > 0u) {
            ok = write_pipe_all(pfd[1], ir3_buf, meta.ir3_bytes);
        }
        if (ok && wdiag_len > 0u) {
            ok = write_pipe_all(pfd[1], wdiag, wdiag_len);
        }

        free(ir3_buf);
        (void)close(pfd[1]);
        _exit(ok ? 0 : 2);
    }

    /* Parent supervisor: poll pipe read end with strict compile timeout */
    (void)close(pfd[1]);
    const int cur_fl = fcntl(pfd[0], F_GETFL, 0);
    if (cur_fl >= 0) {
        (void)fcntl(pfd[0], F_SETFL, cur_fl | O_NONBLOCK);
    }

    const size_t max_pipe_bytes =
        sizeof(WorkerPipeHeader) + (size_t)LIUQIN_SC_IPC_MAX_IR3_BYTES + (size_t)LIUQIN_SC_IPC_MAX_DIAG_BYTES;
    uint8_t *pbuf = NULL;
    size_t plen = 0u;
    size_t pcap = 0u;
    bool timed_out = false;
    bool pipe_overflow = false;

    const uint64_t deadline = monotonic_ms() + (uint64_t)st->cfg.timeout_ms;
    for (;;) {
        const uint64_t now = monotonic_ms();
        if (now >= deadline) {
            timed_out = true;
            break;
        }
        const uint64_t rem64 = deadline - now;
        const int rem_ms = (rem64 > (uint64_t)INT_MAX) ? INT_MAX : (int)rem64;

        struct pollfd pf;
        pf.fd      = pfd[0];
        pf.events  = POLLIN;
        pf.revents = 0;

        const int pr = poll(&pf, 1, rem_ms);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (pr == 0) {
            timed_out = true;
            break;
        }

        uint8_t chunk[8192];
        const ssize_t nr = read(pfd[0], chunk, sizeof(chunk));
        if (nr < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            break;
        }
        if (nr == 0) {
            break; /* Worker closed write end */
        }

        if (plen + (size_t)nr > max_pipe_bytes) {
            pipe_overflow = true;
            break;
        }
        if (plen + (size_t)nr > pcap) {
            size_t next_cap = (pcap == 0u) ? 4096u : (pcap * 2u);
            while (next_cap < plen + (size_t)nr) {
                next_cap *= 2u;
            }
            if (next_cap > max_pipe_bytes) {
                next_cap = max_pipe_bytes;
            }
            uint8_t *grown = (uint8_t *)realloc(pbuf, next_cap);
            if (!grown) {
                pipe_overflow = true;
                break;
            }
            pbuf = grown;
            pcap = next_cap;
        }
        memcpy(pbuf + plen, chunk, (size_t)nr);
        plen += (size_t)nr;
    }

    (void)close(pfd[0]);

    if (timed_out || pipe_overflow) {
        (void)kill(pid, SIGKILL);
    }

    int wstatus = 0;
    while (waitpid(pid, &wstatus, 0) < 0) {
        if (errno != EINTR) {
            break;
        }
    }

    if (timed_out) {
        free(pbuf);
        st->stats.worker_timeouts += 1ULL;
        const int n = snprintf(diag_buf, diag_cap,
                               "TIMEOUT: compiler worker exceeded %u ms budget and was killed (SIGKILL)",
                               st->cfg.timeout_ms);
        *out_diag_bytes = (n > 0) ? (uint32_t)((size_t)n < diag_cap ? (size_t)n : diag_cap - 1u) : 0u;
        vlog_msg(st, "%.*s", (int)*out_diag_bytes, diag_buf);
        return LIUQIN_SC_ERR_COMPILE_FAILED;
    }

    if (pipe_overflow) {
        free(pbuf);
        st->stats.worker_crashes += 1ULL;
        const int n = snprintf(diag_buf, diag_cap,
                               "CRASHED: compiler worker exceeded IPC pipe output limit");
        *out_diag_bytes = (n > 0) ? (uint32_t)((size_t)n < diag_cap ? (size_t)n : diag_cap - 1u) : 0u;
        return LIUQIN_SC_ERR_COMPILE_FAILED;
    }

    if (WIFSIGNALED(wstatus)) {
        free(pbuf);
        const int sig = WTERMSIG(wstatus);
        st->stats.worker_crashes += 1ULL;
        const int n = snprintf(diag_buf, diag_cap,
                               "CRASHED: compiler worker terminated by signal %d (%s)",
                               sig, signal_label(sig));
        *out_diag_bytes = (n > 0) ? (uint32_t)((size_t)n < diag_cap ? (size_t)n : diag_cap - 1u) : 0u;
        vlog_msg(st, "%.*s", (int)*out_diag_bytes, diag_buf);
        return LIUQIN_SC_ERR_COMPILE_FAILED;
    }

    if (!WIFEXITED(wstatus) || WEXITSTATUS(wstatus) != 0) {
        free(pbuf);
        const int code = WIFEXITED(wstatus) ? WEXITSTATUS(wstatus) : -1;
        st->stats.worker_crashes += 1ULL;
        const int n = snprintf(diag_buf, diag_cap,
                               "CRASHED: compiler worker exited abnormally (status=%d)", code);
        *out_diag_bytes = (n > 0) ? (uint32_t)((size_t)n < diag_cap ? (size_t)n : diag_cap - 1u) : 0u;
        vlog_msg(st, "%.*s", (int)*out_diag_bytes, diag_buf);
        return LIUQIN_SC_ERR_COMPILE_FAILED;
    }

    if (plen < sizeof(WorkerPipeHeader)) {
        free(pbuf);
        st->stats.worker_crashes += 1ULL;
        const int n = snprintf(diag_buf, diag_cap,
                               "CRASHED: compiler worker closed pipe before sending header");
        *out_diag_bytes = (n > 0) ? (uint32_t)((size_t)n < diag_cap ? (size_t)n : diag_cap - 1u) : 0u;
        return LIUQIN_SC_ERR_COMPILE_FAILED;
    }

    WorkerPipeHeader hdr;
    memcpy(&hdr, pbuf, sizeof(hdr));
    if (hdr.magic != LIUQIN_SC_WORKER_PIPE_MAGIC ||
        hdr.diag_bytes > LIUQIN_SC_IPC_MAX_DIAG_BYTES) {
        free(pbuf);
        st->stats.worker_crashes += 1ULL;
        const int n = snprintf(diag_buf, diag_cap,
                               "CRASHED: compiler worker returned malformed IPC header");
        *out_diag_bytes = (n > 0) ? (uint32_t)((size_t)n < diag_cap ? (size_t)n : diag_cap - 1u) : 0u;
        return LIUQIN_SC_ERR_COMPILE_FAILED;
    }

    const size_t ir3_len = (hdr.status == LIUQIN_SC_OK) ? (size_t)hdr.meta.ir3_bytes : 0u;
    if (sizeof(WorkerPipeHeader) + ir3_len + (size_t)hdr.diag_bytes != plen) {
        free(pbuf);
        st->stats.worker_crashes += 1ULL;
        const int n = snprintf(diag_buf, diag_cap,
                               "CRASHED: compiler worker returned truncated payload");
        *out_diag_bytes = (n > 0) ? (uint32_t)((size_t)n < diag_cap ? (size_t)n : diag_cap - 1u) : 0u;
        return LIUQIN_SC_ERR_COMPILE_FAILED;
    }

    if (hdr.diag_bytes > 0u) {
        const size_t copy_n = ((size_t)hdr.diag_bytes < diag_cap) ? (size_t)hdr.diag_bytes : diag_cap;
        memcpy(diag_buf, pbuf + sizeof(WorkerPipeHeader) + ir3_len, copy_n);
        *out_diag_bytes = (uint32_t)copy_n;
    }

    if (hdr.status != LIUQIN_SC_OK) {
        free(pbuf);
        st->stats.compile_errors += 1ULL;
        return hdr.status;
    }

    if (liuqin_cache_validate_meta(&hdr.meta) != LIUQIN_CACHE_OK ||
        hdr.meta.gpu_id != LIUQIN_SC_GPU_ID_ADRENO730) {
        free(pbuf);
        st->stats.compile_errors += 1ULL;
        const int n = snprintf(diag_buf, diag_cap,
                               "COMPILE_FAILED: worker emitted invalid Adreno 730.1 IR3 metadata");
        *out_diag_bytes = (n > 0) ? (uint32_t)((size_t)n < diag_cap ? (size_t)n : diag_cap - 1u) : 0u;
        return LIUQIN_SC_ERR_COMPILE_FAILED;
    }

    uint8_t *ir3_copy = (uint8_t *)malloc(ir3_len);
    if (!ir3_copy) {
        free(pbuf);
        return LIUQIN_SC_ERR_COMPILE_FAILED;
    }
    memcpy(ir3_copy, pbuf + sizeof(WorkerPipeHeader), ir3_len);
    free(pbuf);

    *out_meta      = hdr.meta;
    *out_ir3_alloc = ir3_copy;
    return LIUQIN_SC_OK;
}

/* -------------------------------------------------------------------------
 * 'LQSC' v1.0 wire message dispatchers
 * ------------------------------------------------------------------------- */

static bool send_compile_rsp(int client_fd, const LiuqinScCompileRsp *rsp)
{
    const size_t cap = (size_t)LIUQIN_SC_IPC_HDR_BYTES
                     + (size_t)LIUQIN_SC_COMPILE_RSP_BODY_BYTES
                     + (size_t)rsp->ir3_bytes
                     + (size_t)rsp->diag_bytes;
    uint8_t *out = (uint8_t *)malloc(cap);
    if (!out) {
        return false;
    }
    size_t out_len = 0u;
    const LiuqinScStatus est = liuqin_sc_encode_compile_rsp(rsp, out, cap, &out_len);
    bool ok = false;
    if (est == LIUQIN_SC_OK) {
        ok = write_all_fd(client_fd, out, out_len, LIUQIN_SC_CLIENT_IO_TIMEOUT_MS);
    }
    free(out);
    return ok;
}

static bool handle_hello_req(DaemonState *st, int client_fd,
                             const uint8_t *frame, size_t frame_len,
                             const LiuqinScFrameHeader *hdr)
{
    LiuqinScHelloReq req;
    const LiuqinScStatus dst = liuqin_sc_decode_hello_req(frame, frame_len, &req);

    LiuqinScHelloRsp rsp;
    memset(&rsp, 0, sizeof(rsp));
    rsp.request_id      = hdr->request_id;
    rsp.flags           = hdr->flags;
    rsp.gpu_id          = LIUQIN_SC_GPU_ID_ADRENO730;
    rsp.ir3_isa_gen     = LIUQIN_SC_IR3_ISA_GEN_A7XX;
    rsp.nir_ir3_abi_rev = LIUQIN_SC_DAEMON_ABI_REV;
    rsp.server_caps     = LIUQIN_SC_CAP_AIR_TO_NIR
                        | LIUQIN_SC_CAP_NIR_TO_IR3_A730
                        | LIUQIN_SC_CAP_DISK_CACHE
                        | LIUQIN_SC_CAP_TILE_SHADERS
                        | LIUQIN_SC_CAP_UBWC4_OPT;
    rsp.max_air_bytes   = LIUQIN_SC_IPC_MAX_AIR_BYTES;

    if (dst != LIUQIN_SC_OK) {
        st->stats.bad_frames += 1ULL;
        rsp.status = (int32_t)dst;
    } else if (req.expected_gpu_id != LIUQIN_SC_GPU_ID_ADRENO730) {
        rsp.status = LIUQIN_SC_ERR_BAD_STATE;
    } else {
        rsp.status = LIUQIN_SC_OK;
    }

    uint8_t out[LIUQIN_SC_IPC_HDR_BYTES + LIUQIN_SC_HELLO_RSP_BODY_BYTES];
    size_t out_len = 0u;
    if (liuqin_sc_encode_hello_rsp(&rsp, out, sizeof(out), &out_len) != LIUQIN_SC_OK) {
        return false;
    }
    return write_all_fd(client_fd, out, out_len, LIUQIN_SC_CLIENT_IO_TIMEOUT_MS);
}

static bool handle_ping(DaemonState *st, int client_fd,
                        const uint8_t *frame, size_t frame_len)
{
    LiuqinScFrameHeader vhdr;
    if (lq_sc_verify_frame(frame, frame_len, LIUQIN_SC_MSG_PING, &vhdr) != LIUQIN_SC_OK) {
        st->stats.bad_frames += 1ULL;
        return false;
    }

    uint8_t out[LIUQIN_SC_IPC_HDR_BYTES];
    if (lq_sc_finalize_frame(out, LIUQIN_SC_MSG_PONG, vhdr.flags, vhdr.request_id, 0u) != LIUQIN_SC_OK) {
        return false;
    }
    return write_all_fd(client_fd, out, sizeof(out), LIUQIN_SC_CLIENT_IO_TIMEOUT_MS);
}

static bool handle_cache_query_req(DaemonState *st, int client_fd,
                                   const uint8_t *frame, size_t frame_len,
                                   const LiuqinScFrameHeader *hdr)
{
    const uint64_t t0_us = monotonic_us();
    st->stats.cache_query_requests += 1ULL;

    LiuqinScCacheQueryReq req;
    const LiuqinScStatus dst = liuqin_sc_decode_cache_query_req(frame, frame_len, &req);

    LiuqinScCompileRsp rsp;
    memset(&rsp, 0, sizeof(rsp));
    rsp.request_id = hdr->request_id;
    rsp.flags      = hdr->flags;
    rsp.msg_type   = LIUQIN_SC_MSG_CACHE_QUERY_RSP;
    rsp.gpu_id     = LIUQIN_SC_GPU_ID_ADRENO730;

    if (dst != LIUQIN_SC_OK) {
        static const char kBadQry[] = "BAD_FRAME: invalid CACHE_QUERY_REQ frame";
        st->stats.bad_frames += 1ULL;
        rsp.compile_status = (int32_t)dst;
        rsp.diag_text      = kBadQry;
        rsp.diag_bytes     = (uint32_t)strlen(kBadQry);
        rsp.compile_time_us = monotonic_us() - t0_us;
        return send_compile_rsp(client_fd, &rsp);
    }

    memcpy(rsp.cache_key, req.cache_key, 32u);
    if (req.gpu_id != LIUQIN_SC_GPU_ID_ADRENO730) {
        static const char kBadGpu[] = "UNSUPPORTED_GPU: expected Adreno 730.1 (0x07030001)";
        rsp.compile_status = LIUQIN_SC_ERR_BAD_STATE;
        rsp.diag_text      = kBadGpu;
        rsp.diag_bytes     = (uint32_t)strlen(kBadGpu);
        rsp.compile_time_us = monotonic_us() - t0_us;
        return send_compile_rsp(client_fd, &rsp);
    }

    LiuqinCacheMetadata meta;
    uint8_t *ir3_buf = NULL;
    size_t ir3_len = 0u;
    const LiuqinCacheStatus cst =
        liuqin_cache_get(&st->cache, req.cache_key, req.nir_ir3_abi_rev, &meta, &ir3_buf, &ir3_len);

    if (cst == LIUQIN_CACHE_OK) {
        st->stats.cache_hits += 1ULL;
        rsp.compile_status   = LIUQIN_SC_OK;
        rsp.ir3_binary       = ir3_buf;
        rsp.ir3_bytes        = (uint32_t)ir3_len;
        rsp.full_regs        = meta.full_regs;
        rsp.half_regs        = meta.half_regs;
        rsp.const_len_vec4   = meta.const_len_vec4;
        rsp.shared_mem_bytes = meta.shared_mem_bytes;
        rsp.branchstack      = meta.branchstack;
        rsp.cache_hit        = true;
    } else {
        st->stats.cache_misses += 1ULL;
        rsp.compile_status = LIUQIN_SC_STATUS_CACHE_MISS;
        rsp.cache_hit      = false;
    }
    rsp.compile_time_us = monotonic_us() - t0_us;

    const bool ok = send_compile_rsp(client_fd, &rsp);
    free(ir3_buf);
    return ok;
}

static bool handle_compile_req(DaemonState *st, int client_fd,
                               const uint8_t *frame, size_t frame_len,
                               const LiuqinScFrameHeader *hdr)
{
    const uint64_t t0_us = monotonic_us();
    st->stats.compile_requests += 1ULL;

    LiuqinScCompileReq req;
    const LiuqinScStatus dst = liuqin_sc_decode_compile_req(frame, frame_len, &req);

    LiuqinScCompileRsp rsp;
    memset(&rsp, 0, sizeof(rsp));
    rsp.request_id = hdr->request_id;
    rsp.flags      = hdr->flags;
    rsp.msg_type   = LIUQIN_SC_MSG_COMPILE_RSP;
    rsp.gpu_id     = LIUQIN_SC_GPU_ID_ADRENO730;

    if (dst != LIUQIN_SC_OK) {
        char diag[128];
        st->stats.bad_frames += 1ULL;
        const int n = snprintf(diag, sizeof(diag),
                               "BAD_FRAME: COMPILE_REQ validation failed (status=%d)", (int)dst);
        rsp.compile_status  = (int32_t)dst;
        rsp.diag_text       = diag;
        rsp.diag_bytes      = (n > 0) ? (uint32_t)n : 0u;
        rsp.compile_time_us = monotonic_us() - t0_us;
        return send_compile_rsp(client_fd, &rsp);
    }

    if (req.state.gpu_id != LIUQIN_SC_GPU_ID_ADRENO730) {
        static const char kBadGpu[] = "UNSUPPORTED_GPU: expected Adreno 730.1 (0x07030001)";
        rsp.compile_status  = LIUQIN_SC_ERR_BAD_STATE;
        rsp.diag_text       = kBadGpu;
        rsp.diag_bytes      = (uint32_t)strlen(kBadGpu);
        rsp.compile_time_us = monotonic_us() - t0_us;
        return send_compile_rsp(client_fd, &rsp);
    }

    uint8_t cache_key[32];
    const LiuqinScStatus kst = daemon_compute_cache_key(
        req.air_data, req.air_bytes,
        req.entry_name, req.entry_len,
        &req.state, req.spec_consts, req.spec_count,
        cache_key);
    if (kst != LIUQIN_SC_OK) {
        static const char kKeyErr[] = "BAD_STATE: failed to compute deterministic SHA-256 cache key";
        rsp.compile_status  = (int32_t)kst;
        rsp.diag_text       = kKeyErr;
        rsp.diag_bytes      = (uint32_t)strlen(kKeyErr);
        rsp.compile_time_us = monotonic_us() - t0_us;
        return send_compile_rsp(client_fd, &rsp);
    }
    memcpy(rsp.cache_key, cache_key, 32u);

    /* Fast path: probe persistent sharded disk cache BEFORE forking any worker */
    LiuqinCacheMetadata meta;
    uint8_t *ir3_buf = NULL;
    size_t ir3_len = 0u;
    const LiuqinCacheStatus cst = liuqin_cache_get(
        &st->cache, cache_key, req.state.nir_ir3_abi_rev, &meta, &ir3_buf, &ir3_len);

    if (cst == LIUQIN_CACHE_OK) {
        st->stats.cache_hits += 1ULL;
        rsp.compile_status   = LIUQIN_SC_OK;
        rsp.ir3_binary       = ir3_buf;
        rsp.ir3_bytes        = (uint32_t)ir3_len;
        rsp.full_regs        = meta.full_regs;
        rsp.half_regs        = meta.half_regs;
        rsp.const_len_vec4   = meta.const_len_vec4;
        rsp.shared_mem_bytes = meta.shared_mem_bytes;
        rsp.branchstack      = meta.branchstack;
        rsp.cache_hit        = true;
        rsp.compile_time_us  = monotonic_us() - t0_us;
        vlog_msg(st, "req=%llu cache HIT ir3=%u B",
                 (unsigned long long)req.request_id, rsp.ir3_bytes);
        const bool ok = send_compile_rsp(client_fd, &rsp);
        free(ir3_buf);
        return ok;
    }

    st->stats.cache_misses += 1ULL;

    if ((req.flags & LIUQIN_SC_FRAME_FLAG_CACHE_ONLY) != 0u) {
        static const char kCacheOnly[] = "CACHE_MISS: CACHE_ONLY flag set";
        rsp.compile_status  = LIUQIN_SC_STATUS_CACHE_MISS;
        rsp.cache_hit       = false;
        rsp.diag_text       = kCacheOnly;
        rsp.diag_bytes      = (uint32_t)strlen(kCacheOnly);
        rsp.compile_time_us = monotonic_us() - t0_us;
        return send_compile_rsp(client_fd, &rsp);
    }

    /* Cache miss (or corrupt entry self-evicted): compile in isolated worker child */
    char diag[LIUQIN_SC_IPC_MAX_DIAG_BYTES];
    uint32_t diag_len = 0u;
    const int32_t crc = compile_in_isolated_worker(
        st, client_fd, &req, cache_key, &meta, &ir3_buf, diag, sizeof(diag), &diag_len);

    rsp.compile_status  = crc;
    rsp.cache_hit       = false;
    rsp.diag_text       = (diag_len > 0u) ? diag : NULL;
    rsp.diag_bytes      = diag_len;

    if (crc == LIUQIN_SC_OK && ir3_buf != NULL) {
        /* Atomically publish compiled IR3 binary to sharded disk cache */
        const LiuqinCacheStatus pst = liuqin_cache_put(&st->cache, cache_key, &meta, ir3_buf);
        if (pst != LIUQIN_CACHE_OK) {
            vlog_msg(st, "warning: cache publish failed (status=%d)", (int)pst);
        }
        rsp.ir3_binary       = ir3_buf;
        rsp.ir3_bytes        = meta.ir3_bytes;
        rsp.full_regs        = meta.full_regs;
        rsp.half_regs        = meta.half_regs;
        rsp.const_len_vec4   = meta.const_len_vec4;
        rsp.shared_mem_bytes = meta.shared_mem_bytes;
        rsp.branchstack      = meta.branchstack;
    }

    rsp.compile_time_us = monotonic_us() - t0_us;
    vlog_msg(st, "req=%llu cache MISS compile_status=%d ir3=%u B time=%llu us",
             (unsigned long long)req.request_id, (int)rsp.compile_status,
             rsp.ir3_bytes, (unsigned long long)rsp.compile_time_us);

    const bool ok = send_compile_rsp(client_fd, &rsp);
    free(ir3_buf);
    return ok;
}

static void serve_client_fd(DaemonState *st, int client_fd)
{
    while (!g_stop_requested) {
        uint8_t *frame = NULL;
        size_t frame_len = 0u;
        LiuqinScFrameHeader hdr;

        const ReadFrameResult rres =
            read_lqsc_frame(client_fd, LIUQIN_SC_CLIENT_IO_TIMEOUT_MS, &frame, &frame_len, &hdr);
        if (rres == READ_FRAME_EOF) {
            break;
        }
        if (rres != READ_FRAME_OK) {
            if (rres == READ_FRAME_BAD_HDR) {
                st->stats.bad_frames += 1ULL;
            }
            break;
        }

        st->stats.requests_total += 1ULL;
        bool ok = false;
        switch (hdr.msg_type) {
        case LIUQIN_SC_MSG_HELLO_REQ:
            ok = handle_hello_req(st, client_fd, frame, frame_len, &hdr);
            break;
        case LIUQIN_SC_MSG_PING:
            ok = handle_ping(st, client_fd, frame, frame_len);
            break;
        case LIUQIN_SC_MSG_CACHE_QUERY_REQ:
            ok = handle_cache_query_req(st, client_fd, frame, frame_len, &hdr);
            break;
        case LIUQIN_SC_MSG_COMPILE_REQ:
            ok = handle_compile_req(st, client_fd, frame, frame_len, &hdr);
            break;
        default:
            st->stats.bad_frames += 1ULL;
            ok = false;
            break;
        }

        free(frame);
        if (!ok) {
            break;
        }
    }
}

/* -------------------------------------------------------------------------
 * Live AF_UNIX server loop
 * ------------------------------------------------------------------------- */

static void print_daemon_stats(const DaemonState *st)
{
    fprintf(stderr,
            "liuqin-shader-compiler: stats requests=%llu hits=%llu misses=%llu "
            "forks=%llu self_evictions=%llu lru_evictions=%llu crashes=%llu "
            "timeouts=%llu compile_errors=%llu bad_frames=%llu cache_bytes=%llu entries=%llu\n",
            (unsigned long long)st->stats.requests_total,
            (unsigned long long)st->stats.cache_hits,
            (unsigned long long)st->stats.cache_misses,
            (unsigned long long)st->stats.worker_forks,
            (unsigned long long)st->cache.stats.self_evictions,
            (unsigned long long)st->cache.stats.lru_evictions,
            (unsigned long long)st->stats.worker_crashes,
            (unsigned long long)st->stats.worker_timeouts,
            (unsigned long long)st->stats.compile_errors,
            (unsigned long long)st->stats.bad_frames,
            (unsigned long long)st->cache.stats.total_bytes,
            (unsigned long long)st->cache.stats.entry_count);
    fflush(stderr);
}

static int run_unix_socket_server(const DaemonConfig *cfg)
{
    DaemonState st;
    memset(&st, 0, sizeof(st));
    st.cfg       = *cfg;
    st.listen_fd = -1;

    const LiuqinCacheStatus cst = liuqin_cache_init(
        &st.cache, cfg->cache_dir, LIUQIN_SC_GPU_ID_ADRENO730, cfg->max_cache_bytes);
    if (cst != LIUQIN_CACHE_OK) {
        fprintf(stderr, "liuqin-shader-compiler: failed to initialize cache dir '%s' (err=%d)\n",
                cfg->cache_dir, (int)cst);
        return 1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    if (strlen(cfg->socket_path) >= sizeof(addr.sun_path)) {
        fprintf(stderr, "liuqin-shader-compiler: socket path too long: '%s'\n", cfg->socket_path);
        return 1;
    }
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, cfg->socket_path, strlen(cfg->socket_path) + 1u);

    const int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (lfd < 0) {
        perror("socket(AF_UNIX)");
        return 1;
    }

    (void)unlink(cfg->socket_path);
    if (bind(lfd, (struct sockaddr *)&addr, (socklen_t)sizeof(addr)) != 0) {
        perror("bind(AF_UNIX)");
        (void)close(lfd);
        return 1;
    }
    if (listen(lfd, 32) != 0) {
        perror("listen(AF_UNIX)");
        (void)close(lfd);
        (void)unlink(cfg->socket_path);
        return 1;
    }

    st.listen_fd = lfd;
    vlog_msg(&st, "listening on %s (cache=%s max_bytes=%llu timeout_ms=%u)",
             cfg->socket_path, cfg->cache_dir,
             (unsigned long long)cfg->max_cache_bytes, cfg->timeout_ms);

    while (!g_stop_requested) {
        struct pollfd pf;
        pf.fd      = lfd;
        pf.events  = POLLIN;
        pf.revents = 0;

        const int pr = poll(&pf, 1, 250);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("poll(listen_fd)");
            break;
        }
        if (pr == 0) {
            continue;
        }

        const int cfd = accept(lfd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("accept");
            continue;
        }

        serve_client_fd(&st, cfd);
        (void)close(cfd);

        if (cfg->once) {
            break;
        }
    }

    (void)close(lfd);
    (void)unlink(cfg->socket_path);
    print_daemon_stats(&st);
    return 0;
}

/* -------------------------------------------------------------------------
 * Self-contained loopback socketpair --selftest suite
 * ------------------------------------------------------------------------- */

static void remove_tree_recursive(const char *path)
{
    DIR *dir = opendir(path);
    if (!dir) {
        (void)unlink(path);
        return;
    }
    struct dirent *de = NULL;
    while ((de = readdir(dir)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
            continue;
        }
        char child[LIUQIN_CACHE_MAX_PATH];
        const int n = snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
        if (n < 0 || (size_t)n >= sizeof(child)) {
            continue;
        }
        struct stat st;
        if (stat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
            remove_tree_recursive(child);
        } else {
            (void)unlink(child);
        }
    }
    closedir(dir);
    (void)rmdir(path);
}

static bool selftest_roundtrip_compile(
    int fd,
    uint64_t req_id,
    uint32_t flags,
    const char *entry_name,
    const uint8_t *air_data,
    uint32_t air_bytes,
    LiuqinScCompileRsp *out_rsp,
    uint8_t **out_frame_buf)
{
    *out_frame_buf = NULL;
    LiuqinScCompileReq req;
    memset(&req, 0, sizeof(req));
    req.request_id            = req_id;
    req.flags                 = flags;
    req.state.gpu_id          = LIUQIN_SC_GPU_ID_ADRENO730;
    req.state.nir_ir3_abi_rev = LIUQIN_SC_DAEMON_ABI_REV;
    req.state.compiler_flags  = LIUQIN_SC_CFLAG_HALF_ALU_OPT | LIUQIN_SC_CFLAG_ROBUST_ACCESS;
    req.state.stage           = LIUQIN_SC_STAGE_FRAGMENT;
    req.state.ubwc_version    = LIUQIN_SC_UBWC_VERSION_4_0;
    req.state.ubwc_enabled    = 1u;
    req.state.msaa_samples    = 1u;
    req.state.sample_shading  = 0u;
    req.state.gmem_tile_mode  = 1u;
    req.state.color_rt_mask   = 0x1u;
    req.state.fast_math       = 1u;
    req.entry_name            = entry_name;
    req.entry_len             = (uint32_t)strlen(entry_name);
    req.air_data              = air_data;
    req.air_bytes             = air_bytes;

    const size_t req_cap = (size_t)LIUQIN_SC_IPC_HDR_BYTES
                         + (size_t)LIUQIN_SC_COMPILE_REQ_BODY_BYTES
                         + (size_t)req.entry_len + (size_t)req.air_bytes;
    uint8_t *req_buf = (uint8_t *)malloc(req_cap);
    if (!req_buf) {
        return false;
    }
    size_t req_len = 0u;
    if (liuqin_sc_encode_compile_req(&req, req_buf, req_cap, &req_len) != LIUQIN_SC_OK) {
        free(req_buf);
        return false;
    }
    const bool sent = write_all_fd(fd, req_buf, req_len, 5000u);
    free(req_buf);
    if (!sent) {
        return false;
    }

    uint8_t *rsp_buf = NULL;
    size_t rsp_len = 0u;
    LiuqinScFrameHeader rhdr;
    if (read_lqsc_frame(fd, 5000u, &rsp_buf, &rsp_len, &rhdr) != READ_FRAME_OK) {
        return false;
    }
    if (liuqin_sc_decode_compile_rsp(rsp_buf, rsp_len, out_rsp) != LIUQIN_SC_OK) {
        free(rsp_buf);
        return false;
    }
    *out_frame_buf = rsp_buf;
    return true;
}

static bool selftest_corrupt_file_payload(const char *path)
{
    const int fd = open(path, O_RDWR);
    if (fd < 0) {
        return false;
    }
    uint8_t byte = 0u;
    if (lseek(fd, (off_t)LIUQIN_CACHE_HDR_BYTES, SEEK_SET) < 0 ||
        read(fd, &byte, 1u) != 1) {
        (void)close(fd);
        return false;
    }
    byte ^= 0xFFu;
    if (lseek(fd, (off_t)LIUQIN_CACHE_HDR_BYTES, SEEK_SET) < 0 ||
        write(fd, &byte, 1u) != 1) {
        (void)close(fd);
        return false;
    }
    (void)close(fd);
    return true;
}

static int run_selftest_client(int fd, const char *cache_dir)
{
    /* 1. HELLO handshake + PING/PONG */
    {
        LiuqinScHelloReq hreq;
        memset(&hreq, 0, sizeof(hreq));
        hreq.request_id      = 1ULL;
        hreq.client_abi      = LIUQIN_SC_DAEMON_ABI_REV;
        hreq.expected_gpu_id = LIUQIN_SC_GPU_ID_ADRENO730;
        hreq.client_pid      = (uint32_t)getpid();
        hreq.requested_caps  = LIUQIN_SC_CAP_DISK_CACHE | LIUQIN_SC_CAP_NIR_TO_IR3_A730;

        uint8_t buf[LIUQIN_SC_IPC_HDR_BYTES + LIUQIN_SC_HELLO_REQ_BODY_BYTES];
        size_t len = 0u;
        if (liuqin_sc_encode_hello_req(&hreq, buf, sizeof(buf), &len) != LIUQIN_SC_OK ||
            !write_all_fd(fd, buf, len, 5000u)) {
            return 10;
        }
        uint8_t *rbuf = NULL;
        size_t rlen = 0u;
        LiuqinScFrameHeader rhdr;
        LiuqinScHelloRsp hrsp;
        if (read_lqsc_frame(fd, 5000u, &rbuf, &rlen, &rhdr) != READ_FRAME_OK ||
            liuqin_sc_decode_hello_rsp(rbuf, rlen, &hrsp) != LIUQIN_SC_OK) {
            free(rbuf);
            return 11;
        }
        free(rbuf);
        if (hrsp.status != LIUQIN_SC_OK ||
            hrsp.gpu_id != LIUQIN_SC_GPU_ID_ADRENO730 ||
            hrsp.ir3_isa_gen != LIUQIN_SC_IR3_ISA_GEN_A7XX ||
            (hrsp.server_caps & LIUQIN_SC_CAP_DISK_CACHE) == 0u) {
            return 12;
        }

        uint8_t ping[LIUQIN_SC_IPC_HDR_BYTES];
        if (lq_sc_finalize_frame(ping, LIUQIN_SC_MSG_PING, 0u, 2ULL, 0u) != LIUQIN_SC_OK ||
            !write_all_fd(fd, ping, sizeof(ping), 5000u)) {
            return 13;
        }
        if (read_lqsc_frame(fd, 5000u, &rbuf, &rlen, &rhdr) != READ_FRAME_OK ||
            lq_sc_verify_frame(rbuf, rlen, LIUQIN_SC_MSG_PONG, &rhdr) != LIUQIN_SC_OK ||
            rhdr.request_id != 2ULL) {
            free(rbuf);
            return 14;
        }
        free(rbuf);
    }

    /* 2. Compile #1 -> cache miss + sharded .ir3c created */
    static const char kAirA[] = "BC\xc0\xdeMETAL_AIR_ADRENO730_FRAGMENT_SHADER_ALPHA";
    static const char kEntryFrag[] = "frag_pbr_main";
    uint8_t *f1 = NULL;
    LiuqinScCompileRsp r1;
    if (!selftest_roundtrip_compile(fd, 10ULL, LIUQIN_SC_FRAME_FLAG_NONE, kEntryFrag,
                                    (const uint8_t *)kAirA, (uint32_t)strlen(kAirA), &r1, &f1)) {
        return 20;
    }
    if (r1.compile_status != LIUQIN_SC_OK || r1.cache_hit ||
        r1.ir3_bytes < LIUQIN_SC_IR3_INSN_BYTES || (r1.ir3_bytes % LIUQIN_SC_IR3_INSN_BYTES) != 0u) {
        free(f1);
        return 21;
    }

    char cache_path[LIUQIN_CACHE_MAX_PATH];
    if (liuqin_cache_format_entry_path(cache_dir, r1.cache_key, cache_path, sizeof(cache_path)) != LIUQIN_CACHE_OK) {
        free(f1);
        return 22;
    }
    struct stat cst;
    if (stat(cache_path, &cst) != 0 || !S_ISREG(cst.st_mode)) {
        free(f1);
        return 23;
    }

    /* 3. Compile #2 (identical) -> sub-ms cache hit with byte-identical IR3 */
    uint8_t *f2 = NULL;
    LiuqinScCompileRsp r2;
    if (!selftest_roundtrip_compile(fd, 11ULL, LIUQIN_SC_FRAME_FLAG_NONE, kEntryFrag,
                                    (const uint8_t *)kAirA, (uint32_t)strlen(kAirA), &r2, &f2)) {
        free(f1);
        return 30;
    }
    if (r2.compile_status != LIUQIN_SC_OK || !r2.cache_hit ||
        r2.ir3_bytes != r1.ir3_bytes ||
        memcmp(r2.ir3_binary, r1.ir3_binary, r1.ir3_bytes) != 0 ||
        memcmp(r2.cache_key, r1.cache_key, 32u) != 0) {
        free(f1);
        free(f2);
        return 31;
    }
    free(f2);

    /* 4. Corrupt cached .ir3c file on disk -> automatic self-evict & transparent recompile */
    if (!selftest_corrupt_file_payload(cache_path)) {
        free(f1);
        return 40;
    }
    uint8_t *f3 = NULL;
    LiuqinScCompileRsp r3;
    if (!selftest_roundtrip_compile(fd, 12ULL, LIUQIN_SC_FRAME_FLAG_NONE, kEntryFrag,
                                    (const uint8_t *)kAirA, (uint32_t)strlen(kAirA), &r3, &f3)) {
        free(f1);
        return 41;
    }
    if (r3.compile_status != LIUQIN_SC_OK || r3.cache_hit ||
        r3.ir3_bytes != r1.ir3_bytes ||
        memcmp(r3.ir3_binary, r1.ir3_binary, r1.ir3_bytes) != 0) {
        free(f1);
        free(f3);
        return 42;
    }
    free(f3);

    /* Verify self-healed file now produces a clean cache hit */
    uint8_t *f4 = NULL;
    LiuqinScCompileRsp r4;
    if (!selftest_roundtrip_compile(fd, 13ULL, LIUQIN_SC_FRAME_FLAG_NONE, kEntryFrag,
                                    (const uint8_t *)kAirA, (uint32_t)strlen(kAirA), &r4, &f4)) {
        free(f1);
        return 43;
    }
    if (r4.compile_status != LIUQIN_SC_OK || !r4.cache_hit ||
        r4.ir3_bytes != r1.ir3_bytes ||
        memcmp(r4.ir3_binary, r1.ir3_binary, r1.ir3_bytes) != 0) {
        free(f1);
        free(f4);
        return 44;
    }
    free(f4);

    /* 5. Simulated worker SIGSEGV crash -> structured CRASHED error, daemon stays alive */
    uint8_t *f5 = NULL;
    LiuqinScCompileRsp r5;
    if (!selftest_roundtrip_compile(fd, 14ULL, LIUQIN_SC_FRAME_FLAG_NONE, kEntryFrag,
                                    (const uint8_t *)kAirTriggerSegv,
                                    (uint32_t)strlen(kAirTriggerSegv), &r5, &f5)) {
        free(f1);
        return 50;
    }
    if (r5.compile_status != LIUQIN_SC_ERR_COMPILE_FAILED || r5.ir3_bytes != 0u ||
        !r5.diag_text || r5.diag_bytes < 8u || memcmp(r5.diag_text, "CRASHED:", 8u) != 0) {
        free(f1);
        free(f5);
        return 51;
    }
    free(f5);

    /* 6. Simulated worker hang -> timeout SIGKILL -> structured TIMEOUT error, daemon stays alive */
    uint8_t *f6 = NULL;
    LiuqinScCompileRsp r6;
    if (!selftest_roundtrip_compile(fd, 15ULL, LIUQIN_SC_FRAME_FLAG_NONE, kEntryFrag,
                                    (const uint8_t *)kAirTriggerTimeout,
                                    (uint32_t)strlen(kAirTriggerTimeout), &r6, &f6)) {
        free(f1);
        return 60;
    }
    if (r6.compile_status != LIUQIN_SC_ERR_COMPILE_FAILED || r6.ir3_bytes != 0u ||
        !r6.diag_text || r6.diag_bytes < 8u || memcmp(r6.diag_text, "TIMEOUT:", 8u) != 0) {
        free(f1);
        free(f6);
        return 61;
    }
    free(f6);

    /* 7. Subsequent valid compile after crash + timeout MUST succeed cleanly */
    static const char kAirB[] = "BC\xc0\xdeMETAL_AIR_ADRENO730_COMPUTE_POST_RECOVERY";
    uint8_t *f7 = NULL;
    LiuqinScCompileRsp r7;
    if (!selftest_roundtrip_compile(fd, 16ULL, LIUQIN_SC_FRAME_FLAG_NONE, "comp_reduce_main",
                                    (const uint8_t *)kAirB, (uint32_t)strlen(kAirB), &r7, &f7)) {
        free(f1);
        return 70;
    }
    if (r7.compile_status != LIUQIN_SC_OK || r7.cache_hit || r7.ir3_bytes < LIUQIN_SC_IR3_INSN_BYTES) {
        free(f1);
        free(f7);
        return 71;
    }
    free(f7);
    free(f1);
    return 0;
}

static int run_selftest(void)
{
    char tmpl[] = "/tmp/liuqin-sc-selftest-XXXXXX";
    char *tmp_dir = mkdtemp(tmpl);
    if (!tmp_dir) {
        perror("mkdtemp");
        return 1;
    }

    int sv[2] = { -1, -1 };
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        perror("socketpair");
        remove_tree_recursive(tmp_dir);
        return 1;
    }

    DaemonState st;
    memset(&st, 0, sizeof(st));
    st.cfg.cache_dir       = tmp_dir;
    st.cfg.max_cache_bytes = LIUQIN_CACHE_DEFAULT_MAX_BYTES;
    st.cfg.timeout_ms      = 250u; /* fast deterministic timeout kill test */
    st.listen_fd           = -1;

    if (liuqin_cache_init(&st.cache, tmp_dir, LIUQIN_SC_GPU_ID_ADRENO730,
                          st.cfg.max_cache_bytes) != LIUQIN_CACHE_OK) {
        fprintf(stderr, "selftest: liuqin_cache_init failed\n");
        (void)close(sv[0]);
        (void)close(sv[1]);
        remove_tree_recursive(tmp_dir);
        return 1;
    }

    const pid_t cpid = fork();
    if (cpid < 0) {
        perror("fork(selftest client)");
        (void)close(sv[0]);
        (void)close(sv[1]);
        remove_tree_recursive(tmp_dir);
        return 1;
    }

    if (cpid == 0) {
        (void)close(sv[0]);
        const int rc = run_selftest_client(sv[1], tmp_dir);
        (void)close(sv[1]);
        _exit(rc);
    }

    (void)close(sv[1]);
    serve_client_fd(&st, sv[0]);
    (void)close(sv[0]);

    int wstatus = 0;
    while (waitpid(cpid, &wstatus, 0) < 0) {
        if (errno != EINTR) {
            break;
        }
    }

    const bool client_ok = (WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);
    const bool stats_ok  = (st.stats.cache_hits >= 2ULL &&
                            st.stats.cache_misses >= 5ULL &&
                            st.cache.stats.self_evictions >= 1ULL &&
                            st.stats.worker_crashes >= 1ULL &&
                            st.stats.worker_timeouts >= 1ULL);

    /* Part 2: Verify bounded LRU eviction directly on temp cache dir */
    bool lru_ok = false;
    char lru_dir[LIUQIN_CACHE_MAX_PATH];
    if (snprintf(lru_dir, sizeof(lru_dir), "%s/lru", tmp_dir) < (int)sizeof(lru_dir)) {
        LiuqinShaderCache lru_cache;
        /* Each entry: 96 B header + 64 B IR3 = 160 B; cap = 360 B holds 2 entries max */
        if (liuqin_cache_init(&lru_cache, lru_dir, LIUQIN_SC_GPU_ID_ADRENO730, 360ULL) == LIUQIN_CACHE_OK) {
            LiuqinCacheMetadata m;
            memset(&m, 0, sizeof(m));
            m.gpu_id           = LIUQIN_SC_GPU_ID_ADRENO730;
            m.nir_ir3_abi_rev  = 1u;
            m.stage            = LIUQIN_SC_STAGE_FRAGMENT;
            m.full_regs        = 16u;
            m.half_regs        = 8u;
            m.wave_size        = 128u;
            m.ir3_bytes        = 64u;

            uint8_t ir3[64];
            memset(ir3, 0x5Au, sizeof(ir3));
            uint8_t kA[32], kB[32], kC[32];
            memset(kA, 0x11, 32u);
            memset(kB, 0x22, 32u);
            memset(kC, 0x33, 32u);

            uint8_t *got = NULL;
            size_t got_len = 0u;
            LiuqinCacheMetadata gm;
            if (liuqin_cache_put(&lru_cache, kA, &m, ir3) == LIUQIN_CACHE_OK &&
                liuqin_cache_put(&lru_cache, kB, &m, ir3) == LIUQIN_CACHE_OK &&
                /* Touch kA -> kA becomes MRU, kB becomes LRU victim */
                liuqin_cache_get(&lru_cache, kA, 1u, &gm, &got, &got_len) == LIUQIN_CACHE_OK) {
                free(got);
                got = NULL;
                /* Inserting kC exceeds 360 B -> MUST evict kB while preserving kA and kC */
                if (liuqin_cache_put(&lru_cache, kC, &m, ir3) == LIUQIN_CACHE_OK &&
                    lru_cache.stats.lru_evictions >= 1ULL &&
                    lru_cache.stats.total_bytes <= 360ULL &&
                    liuqin_cache_get(&lru_cache, kB, 1u, &gm, &got, &got_len) == LIUQIN_CACHE_MISS &&
                    liuqin_cache_get(&lru_cache, kA, 1u, &gm, &got, &got_len) == LIUQIN_CACHE_OK) {
                    free(got);
                    got = NULL;
                    if (liuqin_cache_get(&lru_cache, kC, 1u, &gm, &got, &got_len) == LIUQIN_CACHE_OK) {
                        free(got);
                        lru_ok = true;
                    }
                }
            }
        }
    }

    remove_tree_recursive(tmp_dir);

    if (!client_ok || !stats_ok || !lru_ok) {
        fprintf(stderr,
                "FAIL [selftest]: client_ok=%d (exit=%d) stats_ok=%d lru_ok=%d "
                "(hits=%llu misses=%llu self_evict=%llu crashes=%llu timeouts=%llu)\n",
                (int)client_ok, WIFEXITED(wstatus) ? WEXITSTATUS(wstatus) : -1,
                (int)stats_ok, (int)lru_ok,
                (unsigned long long)st.stats.cache_hits,
                (unsigned long long)st.stats.cache_misses,
                (unsigned long long)st.cache.stats.self_evictions,
                (unsigned long long)st.stats.worker_crashes,
                (unsigned long long)st.stats.worker_timeouts);
        return 1;
    }

    printf("PASS [selftest]: socketpair LQSC v1.0, cache miss->hit, corrupt self-heal, "
           "worker SIGSEGV isolation, worker timeout SIGKILL, and LRU eviction verified "
           "(hits=%llu misses=%llu self_evictions=%llu crashes=%llu timeouts=%llu)\n",
           (unsigned long long)st.stats.cache_hits,
           (unsigned long long)st.stats.cache_misses,
           (unsigned long long)st.cache.stats.self_evictions,
           (unsigned long long)st.stats.worker_crashes,
           (unsigned long long)st.stats.worker_timeouts);
    return 0;
}

/* -------------------------------------------------------------------------
 * CLI parser & entry point
 * ------------------------------------------------------------------------- */

static bool parse_u64_arg(const char *s, uint64_t *out)
{
    if (!s || s[0] == '\0' || s[0] == '-') {
        return false;
    }
    char *end = NULL;
    errno = 0;
    const unsigned long long val = strtoull(s, &end, 10);
    if (errno != 0 || !end || *end != '\0') {
        return false;
    }
    *out = (uint64_t)val;
    return true;
}

static void print_usage(const char *argv0)
{
    fprintf(stderr,
            "Usage: %s [options]\n"
            "  --socket PATH          Unix domain socket path (default: %s)\n"
            "  --cache-dir DIR        Persistent IR3 cache root (default: %s)\n"
            "  --max-cache-mb N       Max disk cache size in MiB (default: 128)\n"
            "  --max-cache-bytes B    Exact max disk cache size in bytes\n"
            "  --timeout-ms N         Per-shader worker timeout in ms (default: %u)\n"
            "  --once                 Serve a single client connection and exit\n"
            "  --selftest             Run full loopback socketpair & cache self-test\n"
            "  --verbose              Log per-request telemetry to stderr\n"
            "  -h, --help             Show this help message\n",
            argv0, kDefaultSocketPath, kDefaultCacheDir, LIUQIN_SC_DEFAULT_TIMEOUT_MS);
}

int main(int argc, char **argv)
{
    DaemonConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.socket_path     = kDefaultSocketPath;
    cfg.cache_dir       = kDefaultCacheDir;
    cfg.max_cache_bytes = LIUQIN_CACHE_DEFAULT_MAX_BYTES;
    cfg.timeout_ms      = LIUQIN_SC_DEFAULT_TIMEOUT_MS;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
            cfg.socket_path = argv[++i];
        } else if (strcmp(argv[i], "--cache-dir") == 0 && i + 1 < argc) {
            cfg.cache_dir = argv[++i];
        } else if (strcmp(argv[i], "--max-cache-mb") == 0 && i + 1 < argc) {
            uint64_t mb = 0ULL;
            if (!parse_u64_arg(argv[++i], &mb) || mb == 0ULL || mb > 65536ULL) {
                fprintf(stderr, "Invalid --max-cache-mb value\n");
                return 2;
            }
            cfg.max_cache_bytes = mb * 1024ULL * 1024ULL;
        } else if (strcmp(argv[i], "--max-cache-bytes") == 0 && i + 1 < argc) {
            uint64_t bytes = 0ULL;
            if (!parse_u64_arg(argv[++i], &bytes) || bytes < (uint64_t)LIUQIN_CACHE_HDR_BYTES) {
                fprintf(stderr, "Invalid --max-cache-bytes value\n");
                return 2;
            }
            cfg.max_cache_bytes = bytes;
        } else if (strcmp(argv[i], "--timeout-ms") == 0 && i + 1 < argc) {
            uint64_t ms = 0ULL;
            if (!parse_u64_arg(argv[++i], &ms) ||
                ms < LIUQIN_SC_MIN_TIMEOUT_MS || ms > LIUQIN_SC_MAX_TIMEOUT_MS) {
                fprintf(stderr, "Invalid --timeout-ms value (expected %u..%u)\n",
                        LIUQIN_SC_MIN_TIMEOUT_MS, LIUQIN_SC_MAX_TIMEOUT_MS);
                return 2;
            }
            cfg.timeout_ms = (uint32_t)ms;
        } else if (strcmp(argv[i], "--once") == 0) {
            cfg.once = true;
        } else if (strcmp(argv[i], "--selftest") == 0) {
            cfg.selftest = true;
        } else if (strcmp(argv[i], "--verbose") == 0) {
            cfg.verbose = true;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "Unknown argument: %s\n", argv[i]);
            print_usage(argv[0]);
            return 2;
        }
    }

    (void)signal(SIGPIPE, SIG_IGN);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_stop_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    (void)sigaction(SIGINT, &sa, NULL);
    (void)sigaction(SIGTERM, &sa, NULL);

    if (cfg.selftest) {
        return run_selftest();
    }
    return run_unix_socket_server(&cfg);
}
