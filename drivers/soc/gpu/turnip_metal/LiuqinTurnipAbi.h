/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Xiaomi Pad 6 Pro (liuqin, Qualcomm SM8475 / Snapdragon 8+ Gen 1, Adreno 730.1)
 * Phase 3 TurnipMetal Direct-Dispatch GPU ABI:
 *   - Adreno 730.1 hardware constants aligned with LiuqinGpuBringup.cpp,
 *     LiuqinGmuVotes.c, LiuqinSmmu4KStreams.c, and boards/liuqin/board.toml
 *   - Exact A7xx PM4 Type-7 packet encoder & odd-parity verifier (CP_NOP,
 *     CP_WAIT_FOR_IDLE, CP_MEM_WRITE, CP_INDIRECT_BUFFER, CP_EVENT_WRITE,
 *     CP_REG_WRITE)
 *   - Bounded power-of-two ringbuffer with IB1/IB2 4 KiB GPU SMMU IOVA
 *     alignment, bounds, and non-overlap validation
 *   - Adreno 730.1 UBWC 4.0 surface layout calculator (macrotiles, 256 B
 *     pitch alignment, 4 KiB meta/data planes)
 *   - On-chip 2 MiB GMEM tile-binning optimizer (32x16 aligned tiles, 1-4 MRT
 *     + depth/stencil, zero bandwidth spill)
 *   - Direct-dispatch timeline-fence priority submission queue (HIGH/NORMAL/LOW)
 *     with GPU hang watchdog and clean reset/recovery state machine
 *   - XNU IOKit / Host C++17 TurnipMetal bridge C ABI
 *
 * Pure ISO C11 interface: zero dynamic allocation, zero floating point.
 * Compatible with Linux host tests and arm64e-apple-ios27.0 (-mkernel -Werror).
 */

#ifndef LIUQIN_TURNIP_ABI_H
#define LIUQIN_TURNIP_ABI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------
 * SM8475 / Adreno 730.1 hardware constants (single source of truth)
 * ------------------------------------------------------------------------- */

#define LIUQIN_GPU_CHIP_ID              0x07030001u /* Adreno 730.1 (SM8475 cape) */
#define LIUQIN_GPU_FW_CHIP_ID           0x07030100u /* GMU firmware chip ID */

#define LIUQIN_GPU_MMIO_BASE            0x03D00000ULL
#define LIUQIN_GPU_MMIO_SIZE            0x00040000ULL
#define LIUQIN_GPU_GMU_BASE             0x03D6A000ULL
#define LIUQIN_GPU_GMU_SIZE             0x00035000ULL
#define LIUQIN_GPU_SMMU_BASE            0x03DA0000ULL
#define LIUQIN_GPU_SMMU_SIZE            0x00040000ULL
#define LIUQIN_GPU_SMMU_PAGE_SIZE       4096u
#define LIUQIN_GPU_SMMU_PAGE_MASK       4095ULL
#define LIUQIN_GPU_SMMU_SMR_MASK        0x0400u     /* Live post-ABL FDT SMR mask */
#define LIUQIN_GPU_SMMU_SID_GPU0        0u
#define LIUQIN_GPU_SMMU_SID_GPU1        1u
#define LIUQIN_GPU_SMMU_SID_GMU         5u

#define LIUQIN_GPU_GMEM_BASE            0x03C00000ULL
#define LIUQIN_GPU_GMEM_SIZE            2097152u    /* 2 MiB on-chip GMEM */
#define LIUQIN_GPU_GMEM_ALIGN           16384u      /* 16 KiB per-attachment GMEM alignment (A730 4-pipe) */
#define LIUQIN_GPU_A730_CCU_RESERVE     131072u     /* 128 KiB GMEM CCU reserve (64K color + 64K depth) */
#define LIUQIN_GPU_GMEM_TILE_ALIGN_W    32u
#define LIUQIN_GPU_GMEM_TILE_ALIGN_H    16u
#define LIUQIN_GPU_GMEM_TILE_MAX_W      1024u
#define LIUQIN_GPU_GMEM_TILE_MAX_H      1024u
#define LIUQIN_GPU_GMEM_MAX_MRT         4u

#define LIUQIN_GPU_UBWC_VERSION         4u          /* UBWC 4.0 */
#define LIUQIN_GPU_UBWC_PITCH_ALIGN     256u        /* 256-byte data-plane pitch alignment */
#define LIUQIN_GPU_UBWC_META_PITCH_ALIGN 64u        /* 64-byte meta-plane pitch alignment */
#define LIUQIN_GPU_UBWC_META_H_ALIGN    16u         /* 16-row meta-plane height alignment */
#define LIUQIN_GPU_UBWC_PLANE_ALIGN     4096u       /* 4 KiB SMMU plane alignment */
#define LIUQIN_GPU_HIGHEST_BANK_BIT     16u         /* SM8475 highest_bank_bit */
#define LIUQIN_GPU_UBWC_SWIZZLE         6u          /* LVL2 | LVL3 */
#define LIUQIN_GPU_MACROTILE_MODE       1u          /* 8-channel macrotile mode */
#define LIUQIN_GPU_WC_SYNC_REQUIRED     1u          /* pmap_sync_wimg Write-Combining required */

#define LIUQIN_GPU_UCHE_TRAP_BASE       0x1FFFFFFFFF000ULL
#define LIUQIN_GPU_DEFAULT_VA_BASE      0x000001000000ULL
#define LIUQIN_GPU_DEFAULT_VA_LIMIT     0x010000000000ULL /* 1 TiB 40-bit client IOVA window */

/* Xiaomi Pad 6 Pro display dimensions (aligned with boards/liuqin/board.toml) */
#define LIUQIN_GPU_SURFACE_LANDSCAPE_W  2880u
#define LIUQIN_GPU_SURFACE_LANDSCAPE_H  1800u
#define LIUQIN_GPU_SURFACE_PORTRAIT_W   1800u
#define LIUQIN_GPU_SURFACE_PORTRAIT_H   2880u
#define LIUQIN_GPU_SURFACE_MAX_DIM      16384u

/* Adreno 730 CP / RBBM dword register offsets */
#define LIUQIN_REG_RBBM_STATUS          0x00210u
#define LIUQIN_REG_CP_RB_BASE           0x00800u
#define LIUQIN_REG_CP_RB_BASE_HI        0x00801u
#define LIUQIN_REG_CP_RB_CNTL           0x00802u
#define LIUQIN_REG_CP_RB_RPTR_ADDR      0x00804u
#define LIUQIN_REG_CP_RB_RPTR_ADDR_HI   0x00805u
#define LIUQIN_REG_CP_RB_RPTR           0x00806u
#define LIUQIN_REG_CP_RB_WPTR           0x00807u

/* -------------------------------------------------------------------------
 * Adreno 7xx PM4 Type-7 opcodes & packet limits (Mesa Freedreno / Turnip)
 * ------------------------------------------------------------------------- */

#define LIUQIN_PM4_TYPE7_PKT            0x70000000u
#define LIUQIN_PM4_TYPE7_OPCODE_MAX     0x7Fu
#define LIUQIN_PM4_TYPE7_COUNT_MAX      0x7FFFu
#define LIUQIN_PM4_MAX_IB_DWORDS        0x000FFFFFu /* 20-bit A7xx IB_SIZE field (~4 MiB) */
#define LIUQIN_PM4_MAX_MEM_WRITE_DWORDS 1024u
#define LIUQIN_PM4_REG_ADDR_MAX         0x3FFFFu    /* 18-bit A7xx register dword offset */
#define LIUQIN_PM4_REG_TRACKER_MAX      7u

#define LIUQIN_CP_NOP                   0x10u
#define LIUQIN_CP_WAIT_FOR_ME           0x13u
#define LIUQIN_CP_WAIT_MEM_GTE          0x14u
#define LIUQIN_CP_WAIT_FOR_IDLE         0x26u
#define LIUQIN_CP_MEM_WRITE             0x3Du
#define LIUQIN_CP_INDIRECT_BUFFER       0x3Fu
#define LIUQIN_CP_EVENT_WRITE           0x46u
#define LIUQIN_CP_SET_MARKER            0x65u
#define LIUQIN_CP_SET_SECURE_MODE       0x66u
#define LIUQIN_CP_REG_WRITE             0x6Du
#define LIUQIN_CP_MEMCPY                0x75u

/* Common A7xx CP_EVENT_WRITE event codes */
#define LIUQIN_EVENT_CACHE_FLUSH_TS         0x04u
#define LIUQIN_EVENT_PC_CCU_FLUSH_COLOR_TS  0x14u
#define LIUQIN_EVENT_PC_CCU_FLUSH_DEPTH_TS  0x15u
#define LIUQIN_EVENT_CACHE_FLUSH_AND_INV    0x16u
#define LIUQIN_EVENT_CCU_INVALIDATE_DEPTH   0x18u
#define LIUQIN_EVENT_CCU_INVALIDATE_COLOR   0x19u
#define LIUQIN_EVENT_CCU_RESOLVE_CLEAN      0x1Au
#define LIUQIN_EVENT_WRITE_IRQ_BIT          (1u << 31)

/* Ringbuffer & submission queue static capacities (zero dynamic allocation) */
#define LIUQIN_TURNIP_RING_MIN_DWORDS        64u
#define LIUQIN_TURNIP_RING_MAX_DWORDS        65536u
#define LIUQIN_TURNIP_MAX_CONTEXTS           16u
#define LIUQIN_TURNIP_MAX_IBS_PER_SUBMIT     8u
#define LIUQIN_TURNIP_MAX_PENDING            32u
#define LIUQIN_TURNIP_MAX_INFLIGHT           16u
#define LIUQIN_TURNIP_DEFAULT_TIMEOUT_NS     2000000000ULL /* 2.0 s GPU hang timeout */
#define LIUQIN_TURNIP_DEFAULT_STALL_NS       500000000ULL  /* 0.5 s RPTR stall floor */
#define LIUQIN_TURNIP_MAX_CTX_GUILTY_RESETS  3u
#define LIUQIN_TURNIP_MAX_CONSECUTIVE_RESETS 4u

/* Submission flags */
#define LIUQIN_SUBMIT_FLAG_WAIT_IDLE         (1u << 0)
#define LIUQIN_SUBMIT_FLAG_IRQ_NOTIFY        (1u << 1)
#define LIUQIN_SUBMIT_FLAG_WC_BARRIER        (1u << 2)
#define LIUQIN_SUBMIT_FLAG_KNOWN_MASK        0x07u

/* GMEM planner flags */
#define LIUQIN_GMEM_FLAG_NO_CCU_RESERVE      (1u << 0)

/* -------------------------------------------------------------------------
 * Status codes & enumerations
 * ------------------------------------------------------------------------- */

typedef enum LiuqinTurnipStatus {
    LIUQIN_TURNIP_OK                = 0,
    LIUQIN_TURNIP_ERR_INVALID_ARG   = -1,
    LIUQIN_TURNIP_ERR_BAD_PACKET    = -2,
    LIUQIN_TURNIP_ERR_PARITY        = -3,
    LIUQIN_TURNIP_ERR_RING_FULL     = -4,
    LIUQIN_TURNIP_ERR_ZERO_IOVA     = -5,
    LIUQIN_TURNIP_ERR_UNALIGNED     = -6,
    LIUQIN_TURNIP_ERR_IOVA_BOUNDS   = -7,
    LIUQIN_TURNIP_ERR_IOVA_OVERLAP  = -8,
    LIUQIN_TURNIP_ERR_BOUNDS        = -9,
    LIUQIN_TURNIP_ERR_UNSUPPORTED   = -10,
    LIUQIN_TURNIP_ERR_GMEM_OVERFLOW = -11,
    LIUQIN_TURNIP_ERR_QUEUE_FULL    = -12,
    LIUQIN_TURNIP_ERR_NO_CONTEXT    = -13,
    LIUQIN_TURNIP_ERR_CTX_BANNED    = -14,
    LIUQIN_TURNIP_ERR_GPU_HUNG      = -15,
    LIUQIN_TURNIP_ERR_RECOVERY      = -16,
    LIUQIN_TURNIP_ERR_FAULTED       = -17,
    LIUQIN_TURNIP_ERR_STATE         = -18,
    LIUQIN_TURNIP_ERR_INVALID_FENCE = -19,
    LIUQIN_TURNIP_ERR_NO_MEM        = -20
} LiuqinTurnipStatus;

typedef enum LiuqinTurnipIbLevel {
    LIUQIN_IB_LEVEL_1 = 1u,
    LIUQIN_IB_LEVEL_2 = 2u
} LiuqinTurnipIbLevel;

typedef enum LiuqinGpuFormat {
    LIUQIN_GPU_FMT_NONE         = 0u,
    LIUQIN_GPU_FMT_R8_UNORM     = 1u,  /*  8 bpp (1 B/px) */
    LIUQIN_GPU_FMT_R16F         = 2u,  /* 16 bpp (2 B/px) */
    LIUQIN_GPU_FMT_RGB565       = 3u,  /* 16 bpp (2 B/px) */
    LIUQIN_GPU_FMT_D16_UNORM    = 4u,  /* 16 bpp (2 B/px) */
    LIUQIN_GPU_FMT_RGBA8_UNORM  = 5u,  /* 32 bpp (4 B/px) */
    LIUQIN_GPU_FMT_BGRA8_UNORM  = 6u,  /* 32 bpp (4 B/px) */
    LIUQIN_GPU_FMT_BGRX8_UNORM  = 7u,  /* 32 bpp (4 B/px) */
    LIUQIN_GPU_FMT_R32F         = 8u,  /* 32 bpp (4 B/px) */
    LIUQIN_GPU_FMT_D24_S8       = 9u,  /* 32 bpp (4 B/px) */
    LIUQIN_GPU_FMT_RGBA16F      = 10u, /* 64 bpp (8 B/px) */
    LIUQIN_GPU_FMT_D32F_S8      = 11u, /* 64 bpp (8 B/px) */
    LIUQIN_GPU_FMT_RGBA32F      = 12u  /* 128 bpp (16 B/px) */
} LiuqinGpuFormat;

typedef enum LiuqinTurnipPriority {
    LIUQIN_TURNIP_PRIO_HIGH   = 0u, /* WindowServer / SkyLight compositor */
    LIUQIN_TURNIP_PRIO_NORMAL = 1u, /* Interactive Metal applications */
    LIUQIN_TURNIP_PRIO_LOW    = 2u, /* Background compute / prewarm */
    LIUQIN_TURNIP_PRIO_COUNT  = 3u
} LiuqinTurnipPriority;

typedef enum LiuqinTurnipGpuState {
    LIUQIN_GPU_STATE_UNINIT    = 0u,
    LIUQIN_GPU_STATE_READY     = 1u,
    LIUQIN_GPU_STATE_HUNG      = 2u,
    LIUQIN_GPU_STATE_RESETTING = 3u,
    LIUQIN_GPU_STATE_FAULTED   = 4u
} LiuqinTurnipGpuState;

/* -------------------------------------------------------------------------
 * PM4 Type-7 packet parity & header helpers
 * ------------------------------------------------------------------------- */

/*
 * Adreno A6xx/A7xx PM4 odd-parity helper matching Mesa Freedreno/Turnip:
 * returns 1 when `val` has an even number of 1-bits and 0 when odd, so that
 * (field | (parity << width)) ALWAYS has an odd popcount.
 */
static inline uint32_t liuqin_pm4_odd_parity(uint32_t val)
{
    val ^= val >> 16u;
    val ^= val >> 8u;
    val ^= val >> 4u;
    val &= 0xFu;
    return ((~0x6996u) >> val) & 1u;
}

LiuqinTurnipStatus liuqin_pm4_encode_pkt7(uint8_t opcode,
                                          uint16_t count,
                                          uint32_t *out_header);

LiuqinTurnipStatus liuqin_pm4_decode_pkt7(uint32_t header,
                                          uint8_t *out_opcode,
                                          uint16_t *out_count);

/* -------------------------------------------------------------------------
 * Ringbuffer & IB1/IB2 SMMU IOVA validation
 * ------------------------------------------------------------------------- */

typedef struct LiuqinTurnipIbDesc {
    uint64_t            iova;         /* Base GPU IOVA (4 KiB SMMU-aligned, non-zero) */
    uint32_t            offset_bytes; /* Optional byte offset within mapped BO (4 B aligned) */
    uint32_t            dwords;       /* Number of 32-bit PM4 words [1..LIUQIN_PM4_MAX_IB_DWORDS] */
    uint32_t            mapped_bytes; /* Mapped SMMU extent (0 = page-round offset+dwords*4, else 4 KiB aligned) */
    LiuqinTurnipIbLevel level;        /* LIUQIN_IB_LEVEL_1 or LIUQIN_IB_LEVEL_2 */
} LiuqinTurnipIbDesc;

typedef struct LiuqinTurnipRingConfig {
    uint32_t *ring_cpu;     /* Caller-owned ring backing buffer (WC memory in kernel) */
    uint64_t  ring_iova;    /* 4 KiB-aligned GPU SMMU IOVA of ringbuffer */
    uint32_t  ring_dwords;  /* Power-of-two size in dwords [64..65536] */
    uint64_t  fence_iova;   /* 4 KiB-aligned GPU SMMU IOVA of fence page (disjoint from ring) */
    uint64_t  va_base;      /* Inclusive 4 KiB-aligned GPU SMMU VA aperture base */
    uint64_t  va_limit;     /* Exclusive 4 KiB-aligned GPU SMMU VA aperture limit (<= UCHE_TRAP_BASE) */
} LiuqinTurnipRingConfig;

typedef struct LiuqinTurnipRing {
    uint32_t *ring_cpu;
    uint64_t  ring_iova;
    uint64_t  ring_bytes;
    uint32_t  ring_dwords;
    uint32_t  ring_mask;
    uint64_t  fence_iova;
    uint64_t  va_base;
    uint64_t  va_limit;
    uint32_t  rb_wptr;
    uint32_t  rb_rptr;
    uint64_t  total_dwords_emitted;
    uint64_t  wrap_count;
    bool      initialized;
} LiuqinTurnipRing;

LiuqinTurnipStatus liuqin_turnip_ring_init(LiuqinTurnipRing *ring,
                                           const LiuqinTurnipRingConfig *cfg);

void liuqin_turnip_ring_reset_pointers(LiuqinTurnipRing *ring, bool zero_memory);

uint32_t liuqin_turnip_ring_used_dwords(const LiuqinTurnipRing *ring);
uint32_t liuqin_turnip_ring_free_dwords(const LiuqinTurnipRing *ring);

LiuqinTurnipStatus liuqin_turnip_ring_advance_rptr(LiuqinTurnipRing *ring,
                                                   uint32_t new_rptr);

LiuqinTurnipStatus liuqin_turnip_validate_ib(const LiuqinTurnipRing *ring,
                                             const LiuqinTurnipIbDesc *ib,
                                             uint64_t *out_exec_iova,
                                             uint64_t *out_mapped_bytes);

LiuqinTurnipStatus liuqin_turnip_validate_ib_list(const LiuqinTurnipRing *ring,
                                                  const LiuqinTurnipIbDesc *ibs,
                                                  uint32_t ib_count);

LiuqinTurnipStatus liuqin_turnip_ring_emit_nop(LiuqinTurnipRing *ring,
                                               uint16_t payload_dwords,
                                               const uint32_t *payload);

LiuqinTurnipStatus liuqin_turnip_ring_emit_wait_for_idle(LiuqinTurnipRing *ring);

LiuqinTurnipStatus liuqin_turnip_ring_emit_mem_write(LiuqinTurnipRing *ring,
                                                     uint64_t dst_iova,
                                                     const uint32_t *values,
                                                     uint16_t count);

LiuqinTurnipStatus liuqin_turnip_ring_emit_reg_write(LiuqinTurnipRing *ring,
                                                     uint32_t tracker,
                                                     uint32_t reg_dword,
                                                     uint32_t value);

LiuqinTurnipStatus liuqin_turnip_ring_emit_event_write(LiuqinTurnipRing *ring,
                                                       uint8_t event_type,
                                                       bool trigger_irq,
                                                       bool write_timestamp,
                                                       uint64_t ts_iova,
                                                       uint32_t ts_value);

LiuqinTurnipStatus liuqin_turnip_ring_emit_ib(LiuqinTurnipRing *ring,
                                              const LiuqinTurnipIbDesc *ib);

/* -------------------------------------------------------------------------
 * Adreno 730.1 UBWC 4.0 surface layout calculator
 * ------------------------------------------------------------------------- */

typedef struct LiuqinUbwcSurfaceDesc {
    uint32_t        width;
    uint32_t        height;
    LiuqinGpuFormat format;
    uint32_t        samples; /* 1, 2, or 4 (0 treated as 1) */
} LiuqinUbwcSurfaceDesc;

typedef struct LiuqinUbwcLayout {
    LiuqinGpuFormat format;
    uint32_t        width;
    uint32_t        height;
    uint32_t        samples;
    uint32_t        bpp_bytes;        /* Per-sample bytes per pixel (cpp) */
    uint32_t        effective_cpp;    /* bpp_bytes * samples */
    uint32_t        block_w;          /* UBWC 4.0 256 B block width (px) */
    uint32_t        block_h;          /* UBWC 4.0 256 B block height (px) */
    uint32_t        macrotile_w;      /* UBWC 4.0 4 KiB macrotile width (px) */
    uint32_t        macrotile_h;      /* UBWC 4.0 4 KiB macrotile height (px) */
    uint32_t        aligned_width;    /* Width rounded up to macrotile_w */
    uint32_t        aligned_height;   /* Height rounded up to macrotile_h */
    uint32_t        data_pitch_bytes; /* 256 B-aligned data-plane row stride */
    uint32_t        meta_blocks_x;    /* Horizontal UBWC 256 B blocks */
    uint32_t        meta_blocks_y;    /* Vertical UBWC 256 B blocks */
    uint32_t        meta_pitch_bytes; /* 64 B-aligned metadata row pitch */
    uint32_t        meta_height;      /* 16-row-aligned metadata height */
    uint64_t        meta_offset;      /* 0 (meta plane precedes data plane) */
    uint64_t        meta_plane_size;  /* 4 KiB-aligned meta plane size */
    uint64_t        data_offset;      /* == meta_plane_size (4 KiB-aligned) */
    uint64_t        data_plane_size;  /* 4 KiB-aligned pixel data plane size */
    uint64_t        total_size;       /* meta_plane_size + data_plane_size */
    uint32_t        ubwc_version;     /* 4 (UBWC 4.0) */
    uint32_t        highest_bank_bit; /* 16 (SM8475) */
    uint32_t        ubwc_swizzle;     /* 6 (LVL2 | LVL3) */
    uint32_t        macrotile_mode;   /* 1 (8-channel) */
} LiuqinUbwcLayout;

uint32_t liuqin_gpu_format_cpp(LiuqinGpuFormat format);

LiuqinTurnipStatus liuqin_ubwc4_calc_layout(const LiuqinUbwcSurfaceDesc *desc,
                                            LiuqinUbwcLayout *out_layout);

/* -------------------------------------------------------------------------
 * Adreno 730.1 GMEM (2 MiB) tile-binning optimizer
 * ------------------------------------------------------------------------- */

typedef struct LiuqinGmemAttachmentDesc {
    LiuqinGpuFormat format;
    uint32_t        samples; /* 1, 2, or 4 (0 treated as 1) */
} LiuqinGmemAttachmentDesc;

typedef struct LiuqinGmemPassDesc {
    uint32_t                 fb_width;
    uint32_t                 fb_height;
    uint32_t                 color_count; /* 0..4 (if 0, has_depth_stencil must be true) */
    LiuqinGmemAttachmentDesc color[LIUQIN_GPU_GMEM_MAX_MRT];
    bool                     has_depth_stencil;
    LiuqinGmemAttachmentDesc depth_stencil;
    uint32_t                 ccu_reserve_bytes; /* 0 = default 128 KiB unless NO_CCU_RESERVE */
    uint32_t                 flags;
} LiuqinGmemPassDesc;

typedef struct LiuqinGmemAttachmentSlot {
    bool            active;
    LiuqinGpuFormat format;
    uint32_t        samples;
    uint32_t        cpp;
    uint32_t        gmem_offset;      /* 16 KiB-aligned offset within 2 MiB GMEM */
    uint64_t        gmem_addr;        /* LIUQIN_GPU_GMEM_BASE + gmem_offset */
    uint32_t        gmem_pitch_bytes; /* tile_w * cpp * samples */
    uint32_t        gmem_size_bytes;  /* 16 KiB-aligned per-tile footprint */
} LiuqinGmemAttachmentSlot;

typedef struct LiuqinGmemTilingPlan {
    uint32_t                 fb_width;
    uint32_t                 fb_height;
    uint32_t                 tile_w;                /* Multiple of 32, <= 1024 */
    uint32_t                 tile_h;                /* Multiple of 16, <= 1024 */
    uint32_t                 bins_x;                /* ceil(fb_width / tile_w) */
    uint32_t                 bins_y;                /* ceil(fb_height / tile_h) */
    uint32_t                 total_bins;            /* bins_x * bins_y */
    uint32_t                 color_count;
    bool                     has_depth_stencil;
    LiuqinGmemAttachmentSlot color[LIUQIN_GPU_GMEM_MAX_MRT];
    LiuqinGmemAttachmentSlot depth_stencil;
    uint32_t                 attachments_gmem_bytes;
    uint32_t                 ccu_reserve_bytes;
    uint32_t                 total_gmem_bytes;      /* <= LIUQIN_GPU_GMEM_SIZE (2 MiB) */
    uint32_t                 gmem_capacity_bytes;   /* LIUQIN_GPU_GMEM_SIZE (2 MiB) */
    bool                     zero_bandwidth_spill;  /* true iff total_gmem_bytes <= 2 MiB */
} LiuqinGmemTilingPlan;

LiuqinTurnipStatus liuqin_gmem_calc_tiling(const LiuqinGmemPassDesc *pass,
                                           LiuqinGmemTilingPlan *out_plan);

/* -------------------------------------------------------------------------
 * Direct-dispatch timeline-fence priority queue & hang/recovery FSM
 * ------------------------------------------------------------------------- */

typedef struct LiuqinTurnipContext {
    uint32_t             ctx_id;
    uint32_t             pid;
    LiuqinTurnipPriority priority;
    bool                 active;
    bool                 banned;
    uint32_t             guilty_resets;
    uint32_t             innocent_resets;
    uint64_t             submitted_count;
    uint64_t             completed_count;
    uint64_t             last_fence;
} LiuqinTurnipContext;

typedef struct LiuqinTurnipSubmitReq {
    uint32_t           ctx_id;
    uint64_t           wait_fence;    /* 0 = ready immediately; else wait until completed >= wait_fence */
    uint32_t           ib_count;      /* 1..LIUQIN_TURNIP_MAX_IBS_PER_SUBMIT */
    LiuqinTurnipIbDesc ibs[LIUQIN_TURNIP_MAX_IBS_PER_SUBMIT];
    uint64_t           timeout_ns;    /* 0 = use queue default watchdog timeout */
    uint32_t           flags;         /* LIUQIN_SUBMIT_FLAG_* */
} LiuqinTurnipSubmitReq;

typedef struct LiuqinTurnipPendingJob {
    bool                 occupied;
    uint32_t             ctx_id;
    LiuqinTurnipPriority priority;
    uint64_t             fence;
    uint64_t             wait_fence;
    uint64_t             enqueue_seq;
    uint64_t             submit_time_ns;
    uint64_t             timeout_ns;
    uint32_t             flags;
    uint32_t             ib_count;
    LiuqinTurnipIbDesc   ibs[LIUQIN_TURNIP_MAX_IBS_PER_SUBMIT];
} LiuqinTurnipPendingJob;

typedef struct LiuqinTurnipInflightJob {
    bool                 occupied;
    uint32_t             ctx_id;
    LiuqinTurnipPriority priority;
    uint64_t             fence;            /* Client submission fence returned by submit() */
    uint64_t             hw_seq;           /* Strictly monotonic hardware ring sequence in fence_iova */
    uint32_t             rb_start_wptr;
    uint32_t             rb_end_wptr;
    uint64_t             dispatch_time_ns;
    uint64_t             timeout_ns;
} LiuqinTurnipInflightJob;

typedef struct LiuqinTurnipHangInfo {
    bool     hung;
    uint32_t guilty_ctx_id;
    uint64_t guilty_fence;
    uint64_t guilty_hw_seq;
    uint32_t stalled_rptr;
    uint32_t wptr;
    uint64_t elapsed_ns;
    uint64_t stall_ns;
} LiuqinTurnipHangInfo;

typedef struct LiuqinTurnipQueue {
    LiuqinTurnipRing        ring;
    LiuqinTurnipGpuState    gpu_state;
    uint64_t                default_timeout_ns;
    uint64_t                watchdog_stall_ns;
    uint64_t                next_fence;
    uint64_t                next_hw_seq;
    uint64_t                last_dispatched_hw_seq;
    uint64_t                completed_hw_seq;
    uint64_t                last_faulted_fence;
    uint64_t                next_enqueue_seq;
    uint32_t                next_ctx_id;
    uint32_t                active_contexts;
    uint32_t                pending_count;
    uint32_t                inflight_count;
    uint32_t                last_progress_rptr;
    uint64_t                last_progress_ns;
    uint32_t                hang_count;
    uint32_t                recovery_count;
    uint32_t                consecutive_resets;
    uint32_t                recovery_epoch;
    uint64_t                dispatched_by_prio[LIUQIN_TURNIP_PRIO_COUNT];
    LiuqinTurnipContext     contexts[LIUQIN_TURNIP_MAX_CONTEXTS];
    LiuqinTurnipPendingJob  pending[LIUQIN_TURNIP_MAX_PENDING];
    LiuqinTurnipInflightJob inflight[LIUQIN_TURNIP_MAX_INFLIGHT];
} LiuqinTurnipQueue;

LiuqinTurnipStatus liuqin_turnip_queue_init(LiuqinTurnipQueue *q,
                                            const LiuqinTurnipRingConfig *ring_cfg,
                                            uint64_t default_timeout_ns,
                                            uint64_t watchdog_stall_ns);

LiuqinTurnipStatus liuqin_turnip_ctx_create(LiuqinTurnipQueue *q,
                                            uint32_t pid,
                                            LiuqinTurnipPriority priority,
                                            uint32_t *out_ctx_id);

LiuqinTurnipStatus liuqin_turnip_ctx_destroy(LiuqinTurnipQueue *q,
                                             uint32_t ctx_id);

const LiuqinTurnipContext *liuqin_turnip_ctx_find(const LiuqinTurnipQueue *q,
                                                 uint32_t ctx_id);

bool liuqin_turnip_queue_fence_signaled(const LiuqinTurnipQueue *q,
                                        uint64_t fence);

LiuqinTurnipStatus liuqin_turnip_queue_submit(LiuqinTurnipQueue *q,
                                              const LiuqinTurnipSubmitReq *req,
                                              uint64_t now_ns,
                                              uint64_t *out_fence);

LiuqinTurnipStatus liuqin_turnip_queue_dispatch_one(LiuqinTurnipQueue *q,
                                                    uint64_t now_ns,
                                                    uint64_t *out_dispatched_fence,
                                                    uint64_t *out_hw_seq,
                                                    uint32_t *out_new_wptr);

LiuqinTurnipStatus liuqin_turnip_queue_retire(LiuqinTurnipQueue *q,
                                              uint64_t observed_hw_seq,
                                              uint32_t observed_rptr,
                                              uint64_t now_ns,
                                              uint32_t *out_retired_count);

LiuqinTurnipStatus liuqin_turnip_queue_poll_watchdog(LiuqinTurnipQueue *q,
                                                     uint64_t now_ns,
                                                     uint32_t observed_rptr,
                                                     LiuqinTurnipHangInfo *out_hang);

LiuqinTurnipStatus liuqin_turnip_queue_begin_reset(LiuqinTurnipQueue *q,
                                                   uint32_t *out_guilty_ctx_id);

LiuqinTurnipStatus liuqin_turnip_queue_complete_reset(LiuqinTurnipQueue *q,
                                                      uint64_t now_ns);

/* -------------------------------------------------------------------------
 * IOKit / Host TurnipMetal Bridge C ABI (LiuqinTurnipMetalBridge.cpp)
 * ------------------------------------------------------------------------- */

typedef struct LiuqinTurnipHwHooks {
    void (*ring_doorbell)(uint32_t wptr, void *ctx);
    int  (*read_rptr_fence)(uint32_t *out_rptr, uint64_t *out_hw_seq, void *ctx);
    int  (*hw_reset)(void *ctx);
    void (*wc_barrier)(void *ctx);
    void *ctx;
} LiuqinTurnipHwHooks;

typedef struct LiuqinTurnipBridgeConfig {
    LiuqinTurnipRingConfig ring_cfg;
    uint64_t               watchdog_timeout_ns;
    uint64_t               watchdog_stall_ns;
} LiuqinTurnipBridgeConfig;

typedef struct LiuqinTurnipBridgeStatus {
    bool                 initialized;
    uint32_t             chip_id;
    uint32_t             gmem_size;
    uint32_t             ubwc_version;
    uint32_t             smmu_page_size;
    LiuqinTurnipGpuState gpu_state;
    uint64_t             completed_hw_seq;
    uint64_t             last_dispatched_hw_seq;
    uint64_t             last_faulted_fence;
    uint32_t             rb_wptr;
    uint32_t             rb_rptr;
    uint32_t             active_contexts;
    uint32_t             pending_count;
    uint32_t             inflight_count;
    uint32_t             hang_count;
    uint32_t             recovery_count;
    uint32_t             recovery_epoch;
    uint64_t             doorbell_writes;
    uint64_t             hw_reset_calls;
} LiuqinTurnipBridgeStatus;

LiuqinTurnipStatus liuqin_turnip_bridge_init(const LiuqinTurnipBridgeConfig *cfg);
void liuqin_turnip_bridge_shutdown(void);
void liuqin_turnip_bridge_set_hooks(const LiuqinTurnipHwHooks *hooks);

LiuqinTurnipStatus liuqin_turnip_bridge_create_context(uint32_t pid,
                                                       LiuqinTurnipPriority priority,
                                                       uint32_t *out_ctx_id);

LiuqinTurnipStatus liuqin_turnip_bridge_destroy_context(uint32_t ctx_id);

LiuqinTurnipStatus liuqin_turnip_bridge_submit(const LiuqinTurnipSubmitReq *req,
                                               uint64_t now_ns,
                                               uint64_t *out_fence);

bool liuqin_turnip_bridge_fence_signaled(uint64_t fence);

LiuqinTurnipStatus liuqin_turnip_bridge_dispatch_pending(uint64_t now_ns,
                                                         uint32_t *out_dispatched);

LiuqinTurnipStatus liuqin_turnip_bridge_poll_fences(uint64_t now_ns,
                                                    uint32_t *out_retired);

LiuqinTurnipStatus liuqin_turnip_bridge_check_hang_and_recover(uint64_t now_ns,
                                                               LiuqinTurnipHangInfo *out_hang,
                                                               bool *out_recovered);

LiuqinTurnipStatus liuqin_turnip_bridge_get_status(LiuqinTurnipBridgeStatus *out_status);

#ifdef KERNEL
void liuqin_turnip_bridge_start_service(const LiuqinTurnipBridgeConfig *cfg);
#endif

#ifdef __cplusplus
}
#endif

#endif /* LIUQIN_TURNIP_ABI_H */
