/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Xiaomi Pad 6 Pro (liuqin, Qualcomm SM8475 / Snapdragon 8+ Gen 1, Adreno 730.1)
 * Phase 3 TurnipMetal Direct-Dispatch GPU Ringbuffer, UBWC 4.0 Layout Calculator,
 * 2 MiB On-Chip GMEM Tile-Binning Optimizer, and Timeline-Fence Submission Queue.
 *
 * Pure ISO C11 implementation:
 *   - Zero dynamic memory allocation
 *   - Zero floating-point arithmetic
 *   - Compiles cleanly under -Wall -Wextra -Werror on Linux host and
 *     arm64e-apple-ios27.0 (-mkernel)
 */

#include "LiuqinTurnipAbi.h"

/* -------------------------------------------------------------------------
 * Internal pure-C11 freestanding helpers (zero libc / alloc dependencies)
 * ------------------------------------------------------------------------- */

static void lq_memzero(void *dst, size_t bytes)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0u; i < bytes; ++i) {
        p[i] = 0u;
    }
}

static bool lq_is_pow2_u32(uint32_t v)
{
    return (v != 0u) && ((v & (v - 1u)) == 0u);
}

static bool lq_align_up_u32(uint32_t val, uint32_t align, uint32_t *out)
{
    if (!out || !lq_is_pow2_u32(align)) {
        return false;
    }
    const uint32_t mask = align - 1u;
    if (val > UINT32_MAX - mask) {
        return false;
    }
    *out = (val + mask) & ~mask;
    return true;
}

static bool lq_align_up_u64(uint64_t val, uint64_t align, uint64_t *out)
{
    if (!out || align == 0ULL || (align & (align - 1ULL)) != 0ULL) {
        return false;
    }
    const uint64_t mask = align - 1ULL;
    if (val > UINT64_MAX - mask) {
        return false;
    }
    *out = (val + mask) & ~mask;
    return true;
}

static uint32_t lq_div_ceil_u32(uint32_t num, uint32_t den)
{
    return (num / den) + ((num % den) != 0u ? 1u : 0u);
}

static bool lq_range_within(uint64_t base, uint64_t len, uint64_t lo, uint64_t hi)
{
    if (base == 0ULL || len == 0ULL || lo >= hi) {
        return false;
    }
    if (base < lo || base >= hi) {
        return false;
    }
    return len <= (hi - base);
}

static bool lq_ranges_overlap(uint64_t a, uint64_t na, uint64_t b, uint64_t nb)
{
    if (na == 0ULL || nb == 0ULL) {
        return false;
    }
    return (a <= b) ? ((b - a) < na) : ((a - b) < nb);
}

static uint32_t lq_abs_diff_u32(uint32_t a, uint32_t b)
{
    return (a >= b) ? (a - b) : (b - a);
}

/* -------------------------------------------------------------------------
 * PM4 Type-7 packet encoder & odd-parity verifier (Adreno 730.1 / A7xx)
 * ------------------------------------------------------------------------- */

LiuqinTurnipStatus liuqin_pm4_encode_pkt7(uint8_t opcode,
                                          uint16_t count,
                                          uint32_t *out_header)
{
    if (!out_header) {
        return LIUQIN_TURNIP_ERR_INVALID_ARG;
    }
    if (opcode > LIUQIN_PM4_TYPE7_OPCODE_MAX || count > LIUQIN_PM4_TYPE7_COUNT_MAX) {
        return LIUQIN_TURNIP_ERR_BAD_PACKET;
    }

    const uint32_t cnt_field = (uint32_t)count & 0x7FFFu;
    const uint32_t op_field  = (uint32_t)opcode & 0x7Fu;
    const uint32_t cnt_par   = liuqin_pm4_odd_parity(cnt_field);
    const uint32_t op_par    = liuqin_pm4_odd_parity(op_field);

    *out_header = LIUQIN_PM4_TYPE7_PKT
                | cnt_field
                | (cnt_par << 15u)
                | (op_field << 16u)
                | (op_par << 23u);
    return LIUQIN_TURNIP_OK;
}

LiuqinTurnipStatus liuqin_pm4_decode_pkt7(uint32_t header,
                                          uint8_t *out_opcode,
                                          uint16_t *out_count)
{
    if ((header & 0xFF000000u) != LIUQIN_PM4_TYPE7_PKT) {
        return LIUQIN_TURNIP_ERR_BAD_PACKET;
    }

    const uint32_t cnt_field = header & 0x7FFFu;
    const uint32_t cnt_par   = (header >> 15u) & 1u;
    const uint32_t op_field  = (header >> 16u) & 0x7Fu;
    const uint32_t op_par    = (header >> 23u) & 1u;

    if (cnt_par != liuqin_pm4_odd_parity(cnt_field) ||
        op_par != liuqin_pm4_odd_parity(op_field)) {
        return LIUQIN_TURNIP_ERR_PARITY;
    }

    if (out_opcode) {
        *out_opcode = (uint8_t)op_field;
    }
    if (out_count) {
        *out_count = (uint16_t)cnt_field;
    }
    return LIUQIN_TURNIP_OK;
}

/* -------------------------------------------------------------------------
 * Bounded power-of-two PM4 ringbuffer & IB1/IB2 SMMU IOVA validation
 * ------------------------------------------------------------------------- */

static void ring_push_word(LiuqinTurnipRing *ring, uint32_t word)
{
    ring->ring_cpu[ring->rb_wptr] = word;
    ring->rb_wptr = (ring->rb_wptr + 1u) & ring->ring_mask;
    ring->total_dwords_emitted++;
    if (ring->rb_wptr == 0u) {
        ring->wrap_count++;
    }
}

LiuqinTurnipStatus liuqin_turnip_ring_init(LiuqinTurnipRing *ring,
                                           const LiuqinTurnipRingConfig *cfg)
{
    if (!ring || !cfg || !cfg->ring_cpu) {
        return LIUQIN_TURNIP_ERR_INVALID_ARG;
    }

    lq_memzero(ring, sizeof(*ring));

    if (!lq_is_pow2_u32(cfg->ring_dwords) ||
        cfg->ring_dwords < LIUQIN_TURNIP_RING_MIN_DWORDS ||
        cfg->ring_dwords > LIUQIN_TURNIP_RING_MAX_DWORDS) {
        return LIUQIN_TURNIP_ERR_BOUNDS;
    }

    if (cfg->va_base == 0ULL || cfg->va_limit <= cfg->va_base ||
        cfg->va_limit > LIUQIN_GPU_UCHE_TRAP_BASE ||
        (cfg->va_base & LIUQIN_GPU_SMMU_PAGE_MASK) != 0ULL ||
        (cfg->va_limit & LIUQIN_GPU_SMMU_PAGE_MASK) != 0ULL) {
        return LIUQIN_TURNIP_ERR_IOVA_BOUNDS;
    }

    if (cfg->ring_iova == 0ULL || cfg->fence_iova == 0ULL) {
        return LIUQIN_TURNIP_ERR_ZERO_IOVA;
    }

    if ((cfg->ring_iova & LIUQIN_GPU_SMMU_PAGE_MASK) != 0ULL ||
        (cfg->fence_iova & LIUQIN_GPU_SMMU_PAGE_MASK) != 0ULL) {
        return LIUQIN_TURNIP_ERR_UNALIGNED;
    }

    const uint64_t ring_bytes = (uint64_t)cfg->ring_dwords * 4ULL;
    uint64_t ring_mapped = 0ULL;
    if (!lq_align_up_u64(ring_bytes, (uint64_t)LIUQIN_GPU_SMMU_PAGE_SIZE, &ring_mapped)) {
        return LIUQIN_TURNIP_ERR_IOVA_BOUNDS;
    }

    if (!lq_range_within(cfg->ring_iova, ring_mapped, cfg->va_base, cfg->va_limit) ||
        !lq_range_within(cfg->fence_iova, (uint64_t)LIUQIN_GPU_SMMU_PAGE_SIZE,
                         cfg->va_base, cfg->va_limit)) {
        return LIUQIN_TURNIP_ERR_IOVA_BOUNDS;
    }

    if (lq_ranges_overlap(cfg->ring_iova, ring_mapped,
                          cfg->fence_iova, (uint64_t)LIUQIN_GPU_SMMU_PAGE_SIZE)) {
        return LIUQIN_TURNIP_ERR_IOVA_OVERLAP;
    }

    ring->ring_cpu    = cfg->ring_cpu;
    ring->ring_iova   = cfg->ring_iova;
    ring->ring_bytes  = ring_mapped;
    ring->ring_dwords = cfg->ring_dwords;
    ring->ring_mask   = cfg->ring_dwords - 1u;
    ring->fence_iova  = cfg->fence_iova;
    ring->va_base     = cfg->va_base;
    ring->va_limit    = cfg->va_limit;
    ring->rb_wptr     = 0u;
    ring->rb_rptr     = 0u;
    ring->initialized = true;
    return LIUQIN_TURNIP_OK;
}

void liuqin_turnip_ring_reset_pointers(LiuqinTurnipRing *ring, bool zero_memory)
{
    if (!ring || !ring->initialized) {
        return;
    }
    ring->rb_wptr = 0u;
    ring->rb_rptr = 0u;
    if (zero_memory && ring->ring_cpu) {
        for (uint32_t i = 0u; i < ring->ring_dwords; ++i) {
            ring->ring_cpu[i] = 0u;
        }
    }
}

uint32_t liuqin_turnip_ring_used_dwords(const LiuqinTurnipRing *ring)
{
    if (!ring || !ring->initialized) {
        return 0u;
    }
    return (ring->rb_wptr - ring->rb_rptr) & ring->ring_mask;
}

uint32_t liuqin_turnip_ring_free_dwords(const LiuqinTurnipRing *ring)
{
    if (!ring || !ring->initialized) {
        return 0u;
    }
    return ring->ring_mask - liuqin_turnip_ring_used_dwords(ring);
}

LiuqinTurnipStatus liuqin_turnip_ring_advance_rptr(LiuqinTurnipRing *ring,
                                                   uint32_t new_rptr)
{
    if (!ring || !ring->initialized) {
        return LIUQIN_TURNIP_ERR_STATE;
    }
    if (new_rptr >= ring->ring_dwords) {
        return LIUQIN_TURNIP_ERR_BOUNDS;
    }
    ring->rb_rptr = new_rptr;
    return LIUQIN_TURNIP_OK;
}

LiuqinTurnipStatus liuqin_turnip_validate_ib(const LiuqinTurnipRing *ring,
                                             const LiuqinTurnipIbDesc *ib,
                                             uint64_t *out_exec_iova,
                                             uint64_t *out_mapped_bytes)
{
    if (!ring || !ring->initialized || !ib) {
        return LIUQIN_TURNIP_ERR_INVALID_ARG;
    }

    if (ib->level != LIUQIN_IB_LEVEL_1 && ib->level != LIUQIN_IB_LEVEL_2) {
        return LIUQIN_TURNIP_ERR_INVALID_ARG;
    }

    if (ib->iova == 0ULL) {
        return LIUQIN_TURNIP_ERR_ZERO_IOVA;
    }

    if ((ib->iova & LIUQIN_GPU_SMMU_PAGE_MASK) != 0ULL ||
        (ib->offset_bytes & 3u) != 0u) {
        return LIUQIN_TURNIP_ERR_UNALIGNED;
    }

    if (ib->dwords == 0u || ib->dwords > LIUQIN_PM4_MAX_IB_DWORDS) {
        return LIUQIN_TURNIP_ERR_BOUNDS;
    }

    const uint64_t cmd_bytes = (uint64_t)ib->dwords * 4ULL;
    const uint64_t cmd_end   = (uint64_t)ib->offset_bytes + cmd_bytes;
    uint64_t mapped_bytes    = 0ULL;

    if (ib->mapped_bytes == 0u) {
        if (!lq_align_up_u64(cmd_end, (uint64_t)LIUQIN_GPU_SMMU_PAGE_SIZE, &mapped_bytes)) {
            return LIUQIN_TURNIP_ERR_IOVA_BOUNDS;
        }
    } else {
        if ((ib->mapped_bytes & (LIUQIN_GPU_SMMU_PAGE_SIZE - 1u)) != 0u) {
            return LIUQIN_TURNIP_ERR_UNALIGNED;
        }
        mapped_bytes = (uint64_t)ib->mapped_bytes;
        if (cmd_end > mapped_bytes) {
            return LIUQIN_TURNIP_ERR_IOVA_BOUNDS;
        }
    }

    if (!lq_range_within(ib->iova, mapped_bytes, ring->va_base, ring->va_limit)) {
        return LIUQIN_TURNIP_ERR_IOVA_BOUNDS;
    }

    if (lq_ranges_overlap(ib->iova, mapped_bytes, ring->ring_iova, ring->ring_bytes) ||
        lq_ranges_overlap(ib->iova, mapped_bytes, ring->fence_iova,
                          (uint64_t)LIUQIN_GPU_SMMU_PAGE_SIZE)) {
        return LIUQIN_TURNIP_ERR_IOVA_OVERLAP;
    }

    if (out_exec_iova) {
        *out_exec_iova = ib->iova + (uint64_t)ib->offset_bytes;
    }
    if (out_mapped_bytes) {
        *out_mapped_bytes = mapped_bytes;
    }
    return LIUQIN_TURNIP_OK;
}

LiuqinTurnipStatus liuqin_turnip_validate_ib_list(const LiuqinTurnipRing *ring,
                                                  const LiuqinTurnipIbDesc *ibs,
                                                  uint32_t ib_count)
{
    if (!ring || !ring->initialized || !ibs) {
        return LIUQIN_TURNIP_ERR_INVALID_ARG;
    }
    if (ib_count == 0u || ib_count > LIUQIN_TURNIP_MAX_IBS_PER_SUBMIT) {
        return LIUQIN_TURNIP_ERR_BOUNDS;
    }

    uint64_t mapped[LIUQIN_TURNIP_MAX_IBS_PER_SUBMIT];
    uint32_t ib1_count = 0u;

    for (uint32_t i = 0u; i < ib_count; ++i) {
        const LiuqinTurnipStatus st =
            liuqin_turnip_validate_ib(ring, &ibs[i], NULL, &mapped[i]);
        if (st != LIUQIN_TURNIP_OK) {
            return st;
        }
        if (ibs[i].level == LIUQIN_IB_LEVEL_1) {
            ib1_count++;
        }
        for (uint32_t j = 0u; j < i; ++j) {
            if (lq_ranges_overlap(ibs[i].iova, mapped[i], ibs[j].iova, mapped[j])) {
                return LIUQIN_TURNIP_ERR_IOVA_OVERLAP;
            }
        }
    }

    if (ib1_count == 0u) {
        return LIUQIN_TURNIP_ERR_INVALID_ARG;
    }
    return LIUQIN_TURNIP_OK;
}

LiuqinTurnipStatus liuqin_turnip_ring_emit_nop(LiuqinTurnipRing *ring,
                                               uint16_t payload_dwords,
                                               const uint32_t *payload)
{
    if (!ring || !ring->initialized) {
        return LIUQIN_TURNIP_ERR_STATE;
    }
    if (payload_dwords > LIUQIN_PM4_TYPE7_COUNT_MAX ||
        (payload_dwords > 0u && !payload)) {
        return LIUQIN_TURNIP_ERR_INVALID_ARG;
    }

    const uint32_t total = 1u + (uint32_t)payload_dwords;
    if (liuqin_turnip_ring_free_dwords(ring) < total) {
        return LIUQIN_TURNIP_ERR_RING_FULL;
    }

    uint32_t hdr = 0u;
    const LiuqinTurnipStatus st = liuqin_pm4_encode_pkt7(LIUQIN_CP_NOP, payload_dwords, &hdr);
    if (st != LIUQIN_TURNIP_OK) {
        return st;
    }

    ring_push_word(ring, hdr);
    for (uint16_t i = 0u; i < payload_dwords; ++i) {
        ring_push_word(ring, payload[i]);
    }
    return LIUQIN_TURNIP_OK;
}

LiuqinTurnipStatus liuqin_turnip_ring_emit_wait_for_idle(LiuqinTurnipRing *ring)
{
    if (!ring || !ring->initialized) {
        return LIUQIN_TURNIP_ERR_STATE;
    }
    if (liuqin_turnip_ring_free_dwords(ring) < 1u) {
        return LIUQIN_TURNIP_ERR_RING_FULL;
    }

    uint32_t hdr = 0u;
    const LiuqinTurnipStatus st = liuqin_pm4_encode_pkt7(LIUQIN_CP_WAIT_FOR_IDLE, 0u, &hdr);
    if (st != LIUQIN_TURNIP_OK) {
        return st;
    }
    ring_push_word(ring, hdr);
    return LIUQIN_TURNIP_OK;
}

LiuqinTurnipStatus liuqin_turnip_ring_emit_mem_write(LiuqinTurnipRing *ring,
                                                     uint64_t dst_iova,
                                                     const uint32_t *values,
                                                     uint16_t count)
{
    if (!ring || !ring->initialized) {
        return LIUQIN_TURNIP_ERR_STATE;
    }
    if (!values || count == 0u || count > LIUQIN_PM4_MAX_MEM_WRITE_DWORDS) {
        return LIUQIN_TURNIP_ERR_INVALID_ARG;
    }
    if (dst_iova == 0ULL) {
        return LIUQIN_TURNIP_ERR_ZERO_IOVA;
    }
    if ((dst_iova & 3ULL) != 0ULL) {
        return LIUQIN_TURNIP_ERR_UNALIGNED;
    }
    const uint64_t write_bytes = (uint64_t)count * 4ULL;
    if (!lq_range_within(dst_iova, write_bytes, ring->va_base, ring->va_limit)) {
        return LIUQIN_TURNIP_ERR_IOVA_BOUNDS;
    }
    if (lq_ranges_overlap(dst_iova, write_bytes, ring->ring_iova, ring->ring_bytes)) {
        return LIUQIN_TURNIP_ERR_IOVA_OVERLAP;
    }

    const uint16_t pkt_cnt = (uint16_t)(2u + count);
    const uint32_t total   = 1u + (uint32_t)pkt_cnt;
    if (liuqin_turnip_ring_free_dwords(ring) < total) {
        return LIUQIN_TURNIP_ERR_RING_FULL;
    }

    uint32_t hdr = 0u;
    const LiuqinTurnipStatus st = liuqin_pm4_encode_pkt7(LIUQIN_CP_MEM_WRITE, pkt_cnt, &hdr);
    if (st != LIUQIN_TURNIP_OK) {
        return st;
    }

    ring_push_word(ring, hdr);
    ring_push_word(ring, (uint32_t)(dst_iova & 0xFFFFFFFFULL));
    ring_push_word(ring, (uint32_t)(dst_iova >> 32u));
    for (uint16_t i = 0u; i < count; ++i) {
        ring_push_word(ring, values[i]);
    }
    return LIUQIN_TURNIP_OK;
}

LiuqinTurnipStatus liuqin_turnip_ring_emit_reg_write(LiuqinTurnipRing *ring,
                                                     uint32_t tracker,
                                                     uint32_t reg_dword,
                                                     uint32_t value)
{
    if (!ring || !ring->initialized) {
        return LIUQIN_TURNIP_ERR_STATE;
    }
    if (tracker > LIUQIN_PM4_REG_TRACKER_MAX || reg_dword > LIUQIN_PM4_REG_ADDR_MAX) {
        return LIUQIN_TURNIP_ERR_INVALID_ARG;
    }
    if (liuqin_turnip_ring_free_dwords(ring) < 4u) {
        return LIUQIN_TURNIP_ERR_RING_FULL;
    }

    uint32_t hdr = 0u;
    const LiuqinTurnipStatus st = liuqin_pm4_encode_pkt7(LIUQIN_CP_REG_WRITE, 3u, &hdr);
    if (st != LIUQIN_TURNIP_OK) {
        return st;
    }

    ring_push_word(ring, hdr);
    ring_push_word(ring, tracker & 0x7u);
    ring_push_word(ring, reg_dword & LIUQIN_PM4_REG_ADDR_MAX);
    ring_push_word(ring, value);
    return LIUQIN_TURNIP_OK;
}

LiuqinTurnipStatus liuqin_turnip_ring_emit_event_write(LiuqinTurnipRing *ring,
                                                       uint8_t event_type,
                                                       bool trigger_irq,
                                                       bool write_timestamp,
                                                       uint64_t ts_iova,
                                                       uint32_t ts_value)
{
    if (!ring || !ring->initialized) {
        return LIUQIN_TURNIP_ERR_STATE;
    }

    const uint16_t pkt_cnt = write_timestamp ? 4u : 1u;
    const uint32_t total   = 1u + (uint32_t)pkt_cnt;

    if (write_timestamp) {
        if (ts_iova == 0ULL) {
            return LIUQIN_TURNIP_ERR_ZERO_IOVA;
        }
        if ((ts_iova & 3ULL) != 0ULL) {
            return LIUQIN_TURNIP_ERR_UNALIGNED;
        }
        if (!lq_range_within(ts_iova, 4ULL, ring->va_base, ring->va_limit)) {
            return LIUQIN_TURNIP_ERR_IOVA_BOUNDS;
        }
        if (lq_ranges_overlap(ts_iova, 4ULL, ring->ring_iova, ring->ring_bytes)) {
            return LIUQIN_TURNIP_ERR_IOVA_OVERLAP;
        }
    }

    if (liuqin_turnip_ring_free_dwords(ring) < total) {
        return LIUQIN_TURNIP_ERR_RING_FULL;
    }

    uint32_t hdr = 0u;
    const LiuqinTurnipStatus st = liuqin_pm4_encode_pkt7(LIUQIN_CP_EVENT_WRITE, pkt_cnt, &hdr);
    if (st != LIUQIN_TURNIP_OK) {
        return st;
    }

    const uint32_t ev_word = (uint32_t)event_type | (trigger_irq ? LIUQIN_EVENT_WRITE_IRQ_BIT : 0u);
    ring_push_word(ring, hdr);
    ring_push_word(ring, ev_word);
    if (write_timestamp) {
        ring_push_word(ring, (uint32_t)(ts_iova & 0xFFFFFFFFULL));
        ring_push_word(ring, (uint32_t)(ts_iova >> 32u));
        ring_push_word(ring, ts_value);
    }
    return LIUQIN_TURNIP_OK;
}

LiuqinTurnipStatus liuqin_turnip_ring_emit_ib(LiuqinTurnipRing *ring,
                                              const LiuqinTurnipIbDesc *ib)
{
    if (!ring || !ring->initialized || !ib) {
        return LIUQIN_TURNIP_ERR_INVALID_ARG;
    }

    uint64_t exec_iova = 0ULL;
    const LiuqinTurnipStatus vst = liuqin_turnip_validate_ib(ring, ib, &exec_iova, NULL);
    if (vst != LIUQIN_TURNIP_OK) {
        return vst;
    }

    if (liuqin_turnip_ring_free_dwords(ring) < 4u) {
        return LIUQIN_TURNIP_ERR_RING_FULL;
    }

    uint32_t hdr = 0u;
    const LiuqinTurnipStatus hst = liuqin_pm4_encode_pkt7(LIUQIN_CP_INDIRECT_BUFFER, 3u, &hdr);
    if (hst != LIUQIN_TURNIP_OK) {
        return hst;
    }

    ring_push_word(ring, hdr);
    ring_push_word(ring, (uint32_t)(exec_iova & 0xFFFFFFFFULL));
    ring_push_word(ring, (uint32_t)(exec_iova >> 32u));
    ring_push_word(ring, ib->dwords);
    return LIUQIN_TURNIP_OK;
}

/* -------------------------------------------------------------------------
 * Adreno 730.1 UBWC 4.0 surface layout calculator
 * ------------------------------------------------------------------------- */

uint32_t liuqin_gpu_format_cpp(LiuqinGpuFormat format)
{
    switch (format) {
    case LIUQIN_GPU_FMT_R8_UNORM:
        return 1u;
    case LIUQIN_GPU_FMT_R16F:
    case LIUQIN_GPU_FMT_RGB565:
    case LIUQIN_GPU_FMT_D16_UNORM:
        return 2u;
    case LIUQIN_GPU_FMT_RGBA8_UNORM:
    case LIUQIN_GPU_FMT_BGRA8_UNORM:
    case LIUQIN_GPU_FMT_BGRX8_UNORM:
    case LIUQIN_GPU_FMT_R32F:
    case LIUQIN_GPU_FMT_D24_S8:
        return 4u;
    case LIUQIN_GPU_FMT_RGBA16F:
    case LIUQIN_GPU_FMT_D32F_S8:
        return 8u;
    case LIUQIN_GPU_FMT_RGBA32F:
        return 16u;
    case LIUQIN_GPU_FMT_NONE:
    default:
        return 0u;
    }
}

static bool ubwc4_block_macrotile(uint32_t effective_cpp,
                                  uint32_t *block_w,
                                  uint32_t *block_h,
                                  uint32_t *macro_w,
                                  uint32_t *macro_h)
{
    /*
     * Qualcomm Adreno 730 (UBWC 4.0, 8-channel macrotile mode):
     *   - Every UBWC compressed block covers 256 bytes uncompressed
     *   - Every UBWC macrotile covers 4096 bytes (16 compressed blocks)
     */
    switch (effective_cpp) {
    case 1u:  /* 8 bpp */
        *block_w = 16u; *block_h = 16u; *macro_w = 128u; *macro_h = 32u;
        return true;
    case 2u:  /* 16 bpp */
        *block_w = 16u; *block_h = 8u;  *macro_w = 64u;  *macro_h = 32u;
        return true;
    case 4u:  /* 32 bpp (RGBA8 / BGRA8 / BGRX8 / D24S8) */
        *block_w = 16u; *block_h = 4u;  *macro_w = 64u;  *macro_h = 16u;
        return true;
    case 8u:  /* 64 bpp (RGBA16F / D32FS8) */
        *block_w = 8u;  *block_h = 4u;  *macro_w = 32u;  *macro_h = 16u;
        return true;
    case 16u: /* 128 bpp (RGBA32F / 4x MSAA 32bpp) */
        *block_w = 4u;  *block_h = 4u;  *macro_w = 16u;  *macro_h = 16u;
        return true;
    default:
        return false;
    }
}

static bool valid_msaa_samples(uint32_t samples)
{
    return (samples == 1u) || (samples == 2u) || (samples == 4u);
}

LiuqinTurnipStatus liuqin_ubwc4_calc_layout(const LiuqinUbwcSurfaceDesc *desc,
                                            LiuqinUbwcLayout *out_layout)
{
    if (!desc || !out_layout) {
        return LIUQIN_TURNIP_ERR_INVALID_ARG;
    }

    lq_memzero(out_layout, sizeof(*out_layout));

    if (desc->width == 0u || desc->height == 0u ||
        desc->width > LIUQIN_GPU_SURFACE_MAX_DIM ||
        desc->height > LIUQIN_GPU_SURFACE_MAX_DIM) {
        return LIUQIN_TURNIP_ERR_BOUNDS;
    }

    const uint32_t cpp = liuqin_gpu_format_cpp(desc->format);
    if (cpp == 0u) {
        return LIUQIN_TURNIP_ERR_UNSUPPORTED;
    }

    const uint32_t samples = (desc->samples == 0u) ? 1u : desc->samples;
    if (!valid_msaa_samples(samples)) {
        return LIUQIN_TURNIP_ERR_UNSUPPORTED;
    }

    const uint32_t eff_cpp = cpp * samples;
    uint32_t block_w = 0u, block_h = 0u, macro_w = 0u, macro_h = 0u;
    if (!ubwc4_block_macrotile(eff_cpp, &block_w, &block_h, &macro_w, &macro_h)) {
        return LIUQIN_TURNIP_ERR_UNSUPPORTED;
    }

    uint32_t aligned_w = 0u, aligned_h = 0u, data_pitch = 0u;
    if (!lq_align_up_u32(desc->width, macro_w, &aligned_w) ||
        !lq_align_up_u32(desc->height, macro_h, &aligned_h)) {
        return LIUQIN_TURNIP_ERR_BOUNDS;
    }

    const uint64_t raw_pitch_64 = (uint64_t)aligned_w * (uint64_t)eff_cpp;
    if (raw_pitch_64 > (uint64_t)UINT32_MAX ||
        !lq_align_up_u32((uint32_t)raw_pitch_64, LIUQIN_GPU_UBWC_PITCH_ALIGN, &data_pitch)) {
        return LIUQIN_TURNIP_ERR_BOUNDS;
    }

    /* Effective width covered by the 256 B-aligned data pitch */
    const uint32_t pitch_pixels  = data_pitch / eff_cpp;
    const uint32_t meta_blocks_x = lq_div_ceil_u32(pitch_pixels, block_w);
    const uint32_t meta_blocks_y = lq_div_ceil_u32(aligned_h, block_h);

    uint32_t meta_pitch = 0u, meta_height = 0u;
    if (!lq_align_up_u32(meta_blocks_x, LIUQIN_GPU_UBWC_META_PITCH_ALIGN, &meta_pitch) ||
        !lq_align_up_u32(meta_blocks_y, LIUQIN_GPU_UBWC_META_H_ALIGN, &meta_height)) {
        return LIUQIN_TURNIP_ERR_BOUNDS;
    }

    uint64_t meta_plane_size = 0ULL, data_plane_size = 0ULL;
    const uint64_t raw_meta = (uint64_t)meta_pitch * (uint64_t)meta_height;
    const uint64_t raw_data = (uint64_t)data_pitch * (uint64_t)aligned_h;

    if (!lq_align_up_u64(raw_meta, (uint64_t)LIUQIN_GPU_UBWC_PLANE_ALIGN, &meta_plane_size) ||
        !lq_align_up_u64(raw_data, (uint64_t)LIUQIN_GPU_UBWC_PLANE_ALIGN, &data_plane_size)) {
        return LIUQIN_TURNIP_ERR_BOUNDS;
    }

    if (meta_plane_size > UINT64_MAX - data_plane_size) {
        return LIUQIN_TURNIP_ERR_BOUNDS;
    }

    out_layout->format           = desc->format;
    out_layout->width            = desc->width;
    out_layout->height           = desc->height;
    out_layout->samples          = samples;
    out_layout->bpp_bytes        = cpp;
    out_layout->effective_cpp    = eff_cpp;
    out_layout->block_w          = block_w;
    out_layout->block_h          = block_h;
    out_layout->macrotile_w      = macro_w;
    out_layout->macrotile_h      = macro_h;
    out_layout->aligned_width    = aligned_w;
    out_layout->aligned_height   = aligned_h;
    out_layout->data_pitch_bytes = data_pitch;
    out_layout->meta_blocks_x    = meta_blocks_x;
    out_layout->meta_blocks_y    = meta_blocks_y;
    out_layout->meta_pitch_bytes = meta_pitch;
    out_layout->meta_height      = meta_height;
    out_layout->meta_offset      = 0ULL;
    out_layout->meta_plane_size  = meta_plane_size;
    out_layout->data_offset      = meta_plane_size;
    out_layout->data_plane_size  = data_plane_size;
    out_layout->total_size       = meta_plane_size + data_plane_size;
    out_layout->ubwc_version     = LIUQIN_GPU_UBWC_VERSION;
    out_layout->highest_bank_bit = LIUQIN_GPU_HIGHEST_BANK_BIT;
    out_layout->ubwc_swizzle     = LIUQIN_GPU_UBWC_SWIZZLE;
    out_layout->macrotile_mode   = LIUQIN_GPU_MACROTILE_MODE;
    return LIUQIN_TURNIP_OK;
}

/* -------------------------------------------------------------------------
 * Adreno 730.1 GMEM (2 MiB) tile-binning optimizer
 * ------------------------------------------------------------------------- */

static bool gmem_eval_tile(uint32_t tile_w,
                           uint32_t tile_h,
                           const uint32_t *att_bpx,
                           uint32_t att_count,
                           uint32_t usable_gmem,
                           uint32_t *out_bytes)
{
    uint64_t total = 0ULL;
    const uint64_t tile_pixels = (uint64_t)tile_w * (uint64_t)tile_h;

    for (uint32_t i = 0u; i < att_count; ++i) {
        const uint64_t raw = tile_pixels * (uint64_t)att_bpx[i];
        uint64_t aligned = 0ULL;
        if (!lq_align_up_u64(raw, (uint64_t)LIUQIN_GPU_GMEM_ALIGN, &aligned)) {
            return false;
        }
        if (aligned > (uint64_t)usable_gmem - total) {
            return false;
        }
        total += aligned;
    }

    if (out_bytes) {
        *out_bytes = (uint32_t)total;
    }
    return true;
}

LiuqinTurnipStatus liuqin_gmem_calc_tiling(const LiuqinGmemPassDesc *pass,
                                           LiuqinGmemTilingPlan *out_plan)
{
    if (!pass || !out_plan) {
        return LIUQIN_TURNIP_ERR_INVALID_ARG;
    }

    lq_memzero(out_plan, sizeof(*out_plan));

    if (pass->fb_width == 0u || pass->fb_height == 0u ||
        pass->fb_width > LIUQIN_GPU_SURFACE_MAX_DIM ||
        pass->fb_height > LIUQIN_GPU_SURFACE_MAX_DIM) {
        return LIUQIN_TURNIP_ERR_BOUNDS;
    }

    if (pass->color_count > LIUQIN_GPU_GMEM_MAX_MRT ||
        (pass->color_count == 0u && !pass->has_depth_stencil)) {
        return LIUQIN_TURNIP_ERR_INVALID_ARG;
    }

    if ((pass->flags & ~LIUQIN_GMEM_FLAG_NO_CCU_RESERVE) != 0u) {
        return LIUQIN_TURNIP_ERR_INVALID_ARG;
    }

    uint32_t ccu_reserve = 0u;
    if ((pass->flags & LIUQIN_GMEM_FLAG_NO_CCU_RESERVE) != 0u) {
        ccu_reserve = 0u;
    } else if (pass->ccu_reserve_bytes == 0u) {
        ccu_reserve = LIUQIN_GPU_A730_CCU_RESERVE;
    } else {
        ccu_reserve = pass->ccu_reserve_bytes;
    }

    if (ccu_reserve >= LIUQIN_GPU_GMEM_SIZE) {
        return LIUQIN_TURNIP_ERR_GMEM_OVERFLOW;
    }
    const uint32_t usable_gmem = LIUQIN_GPU_GMEM_SIZE - ccu_reserve;

    /* Validate all attachments and collect bytes-per-pixel * samples */
    uint32_t att_bpx[LIUQIN_GPU_GMEM_MAX_MRT + 1u];
    uint32_t att_count = 0u;
    uint32_t color_samples[LIUQIN_GPU_GMEM_MAX_MRT];
    uint32_t color_cpp[LIUQIN_GPU_GMEM_MAX_MRT];
    uint32_t ds_samples = 1u;
    uint32_t ds_cpp = 0u;

    for (uint32_t i = 0u; i < pass->color_count; ++i) {
        const uint32_t cpp = liuqin_gpu_format_cpp(pass->color[i].format);
        const uint32_t smp = (pass->color[i].samples == 0u) ? 1u : pass->color[i].samples;
        if (cpp == 0u || !valid_msaa_samples(smp)) {
            return LIUQIN_TURNIP_ERR_UNSUPPORTED;
        }
        color_cpp[i]     = cpp;
        color_samples[i] = smp;
        att_bpx[att_count++] = cpp * smp;
    }

    if (pass->has_depth_stencil) {
        ds_cpp     = liuqin_gpu_format_cpp(pass->depth_stencil.format);
        ds_samples = (pass->depth_stencil.samples == 0u) ? 1u : pass->depth_stencil.samples;
        if (ds_cpp == 0u || !valid_msaa_samples(ds_samples)) {
            return LIUQIN_TURNIP_ERR_UNSUPPORTED;
        }
        att_bpx[att_count++] = ds_cpp * ds_samples;
    }

    /* Global integer search over feasible (bins_x, minimal bins_y) */
    const uint32_t min_bx = lq_div_ceil_u32(pass->fb_width, LIUQIN_GPU_GMEM_TILE_MAX_W);
    const uint32_t max_bx = lq_div_ceil_u32(pass->fb_width, LIUQIN_GPU_GMEM_TILE_ALIGN_W);
    const uint32_t min_by = lq_div_ceil_u32(pass->fb_height, LIUQIN_GPU_GMEM_TILE_MAX_H);
    const uint32_t max_by = lq_div_ceil_u32(pass->fb_height, LIUQIN_GPU_GMEM_TILE_ALIGN_H);

    bool     found        = false;
    uint32_t best_tw      = 0u;
    uint32_t best_th      = 0u;
    uint32_t best_bx      = 0u;
    uint32_t best_by      = 0u;
    uint32_t best_bins    = UINT32_MAX;
    uint64_t best_waste   = UINT64_MAX;
    uint32_t best_aspect  = UINT32_MAX;
    uint32_t best_bytes   = UINT32_MAX;

    for (uint32_t bx = min_bx; bx <= max_bx; ++bx) {
        uint32_t tw = 0u;
        if (!lq_align_up_u32(lq_div_ceil_u32(pass->fb_width, bx),
                             LIUQIN_GPU_GMEM_TILE_ALIGN_W, &tw) ||
            tw > LIUQIN_GPU_GMEM_TILE_MAX_W) {
            continue;
        }

        /* Quick reject if even minimum tile height (16 px) cannot fit */
        if (!gmem_eval_tile(tw, LIUQIN_GPU_GMEM_TILE_ALIGN_H, att_bpx, att_count,
                            usable_gmem, NULL)) {
            continue;
        }

        /* Binary search smallest by in [min_by, max_by] whose aligned th fits in GMEM */
        uint32_t lo = min_by;
        uint32_t hi = max_by;
        uint32_t chosen_by = 0u;
        uint32_t chosen_th = 0u;
        uint32_t chosen_bytes = 0u;

        while (lo <= hi) {
            const uint32_t mid = lo + ((hi - lo) / 2u);
            uint32_t th = 0u;
            uint32_t bytes = 0u;
            const bool th_ok = lq_align_up_u32(lq_div_ceil_u32(pass->fb_height, mid),
                                               LIUQIN_GPU_GMEM_TILE_ALIGN_H, &th) &&
                               (th <= LIUQIN_GPU_GMEM_TILE_MAX_H);
            if (th_ok && gmem_eval_tile(tw, th, att_bpx, att_count, usable_gmem, &bytes)) {
                chosen_by    = mid;
                chosen_th    = th;
                chosen_bytes = bytes;
                if (mid == min_by) {
                    break;
                }
                hi = mid - 1u;
            } else {
                lo = mid + 1u;
            }
        }

        if (chosen_by == 0u) {
            continue;
        }

        /* Recompute actual bins_x/bins_y covered by (tw, chosen_th) */
        const uint32_t eff_bx = lq_div_ceil_u32(pass->fb_width, tw);
        const uint32_t eff_by = lq_div_ceil_u32(pass->fb_height, chosen_th);
        const uint64_t bins64 = (uint64_t)eff_bx * (uint64_t)eff_by;
        if (bins64 > (uint64_t)UINT32_MAX) {
            continue;
        }
        const uint32_t total_bins = (uint32_t)bins64;
        const uint64_t covered_area =
            ((uint64_t)eff_bx * (uint64_t)tw) * ((uint64_t)eff_by * (uint64_t)chosen_th);
        const uint64_t fb_area = (uint64_t)pass->fb_width * (uint64_t)pass->fb_height;
        const uint64_t waste   = covered_area - fb_area;
        const uint32_t aspect  = lq_abs_diff_u32(tw, chosen_th);

        bool better = !found;
        if (!better) {
            if (total_bins < best_bins) {
                better = true;
            } else if (total_bins == best_bins) {
                if (waste < best_waste) {
                    better = true;
                } else if (waste == best_waste) {
                    if (aspect < best_aspect) {
                        better = true;
                    } else if (aspect == best_aspect && chosen_bytes < best_bytes) {
                        better = true;
                    }
                }
            }
        }

        if (better) {
            found       = true;
            best_tw     = tw;
            best_th     = chosen_th;
            best_bx     = eff_bx;
            best_by     = eff_by;
            best_bins   = total_bins;
            best_waste  = waste;
            best_aspect = aspect;
            best_bytes  = chosen_bytes;
        }
    }

    if (!found) {
        return LIUQIN_TURNIP_ERR_GMEM_OVERFLOW;
    }

    /* Populate per-attachment 16 KiB-aligned GMEM offsets */
    uint32_t offset = 0u;
    const uint64_t tile_px = (uint64_t)best_tw * (uint64_t)best_th;

    for (uint32_t i = 0u; i < pass->color_count; ++i) {
        uint64_t sz64 = 0ULL;
        const uint64_t raw = tile_px * (uint64_t)color_cpp[i] * (uint64_t)color_samples[i];
        (void)lq_align_up_u64(raw, (uint64_t)LIUQIN_GPU_GMEM_ALIGN, &sz64);

        out_plan->color[i].active           = true;
        out_plan->color[i].format           = pass->color[i].format;
        out_plan->color[i].samples          = color_samples[i];
        out_plan->color[i].cpp              = color_cpp[i];
        out_plan->color[i].gmem_offset      = offset;
        out_plan->color[i].gmem_addr        = LIUQIN_GPU_GMEM_BASE + (uint64_t)offset;
        out_plan->color[i].gmem_pitch_bytes = best_tw * color_cpp[i] * color_samples[i];
        out_plan->color[i].gmem_size_bytes  = (uint32_t)sz64;
        offset += (uint32_t)sz64;
    }

    if (pass->has_depth_stencil) {
        uint64_t sz64 = 0ULL;
        const uint64_t raw = tile_px * (uint64_t)ds_cpp * (uint64_t)ds_samples;
        (void)lq_align_up_u64(raw, (uint64_t)LIUQIN_GPU_GMEM_ALIGN, &sz64);

        out_plan->depth_stencil.active           = true;
        out_plan->depth_stencil.format           = pass->depth_stencil.format;
        out_plan->depth_stencil.samples          = ds_samples;
        out_plan->depth_stencil.cpp              = ds_cpp;
        out_plan->depth_stencil.gmem_offset      = offset;
        out_plan->depth_stencil.gmem_addr        = LIUQIN_GPU_GMEM_BASE + (uint64_t)offset;
        out_plan->depth_stencil.gmem_pitch_bytes = best_tw * ds_cpp * ds_samples;
        out_plan->depth_stencil.gmem_size_bytes  = (uint32_t)sz64;
        offset += (uint32_t)sz64;
    }

    out_plan->fb_width               = pass->fb_width;
    out_plan->fb_height              = pass->fb_height;
    out_plan->tile_w                 = best_tw;
    out_plan->tile_h                 = best_th;
    out_plan->bins_x                 = best_bx;
    out_plan->bins_y                 = best_by;
    out_plan->total_bins             = best_bins;
    out_plan->color_count            = pass->color_count;
    out_plan->has_depth_stencil      = pass->has_depth_stencil;
    out_plan->attachments_gmem_bytes = offset;
    out_plan->ccu_reserve_bytes      = ccu_reserve;
    out_plan->total_gmem_bytes       = offset + ccu_reserve;
    out_plan->gmem_capacity_bytes    = LIUQIN_GPU_GMEM_SIZE;
    out_plan->zero_bandwidth_spill   = (out_plan->total_gmem_bytes <= LIUQIN_GPU_GMEM_SIZE);
    return LIUQIN_TURNIP_OK;
}

/* -------------------------------------------------------------------------
 * Direct-dispatch timeline-fence priority queue & hang/recovery FSM
 * ------------------------------------------------------------------------- */

static LiuqinTurnipContext *find_ctx_mut(LiuqinTurnipQueue *q, uint32_t ctx_id)
{
    if (!q || ctx_id == 0u) {
        return NULL;
    }
    for (uint32_t i = 0u; i < LIUQIN_TURNIP_MAX_CONTEXTS; ++i) {
        if (q->contexts[i].active && q->contexts[i].ctx_id == ctx_id) {
            return &q->contexts[i];
        }
    }
    return NULL;
}

static const LiuqinTurnipInflightJob *find_oldest_inflight(const LiuqinTurnipQueue *q)
{
    const LiuqinTurnipInflightJob *oldest = NULL;
    for (uint32_t i = 0u; i < LIUQIN_TURNIP_MAX_INFLIGHT; ++i) {
        if (!q->inflight[i].occupied) {
            continue;
        }
        if (!oldest || q->inflight[i].hw_seq < oldest->hw_seq) {
            oldest = &q->inflight[i];
        }
    }
    return oldest;
}

static uint32_t compute_submit_ring_dwords(const LiuqinTurnipPendingJob *job)
{
    uint32_t needed = 0u;
    for (uint32_t i = 0u; i < job->ib_count; ++i) {
        if (job->ibs[i].level == LIUQIN_IB_LEVEL_1) {
            needed += 4u; /* CP_INDIRECT_BUFFER (header + lo + hi + size) */
        }
    }
    if ((job->flags & LIUQIN_SUBMIT_FLAG_WAIT_IDLE) != 0u) {
        needed += 1u; /* CP_WAIT_FOR_IDLE */
    }
    needed += 5u; /* CP_EVENT_WRITE (CACHE_FLUSH_TS to fence_iova + 8) */
    needed += 5u; /* CP_MEM_WRITE (64-bit monotonic hw_seq to fence_iova) */
    return needed;
}

LiuqinTurnipStatus liuqin_turnip_queue_init(LiuqinTurnipQueue *q,
                                            const LiuqinTurnipRingConfig *ring_cfg,
                                            uint64_t default_timeout_ns,
                                            uint64_t watchdog_stall_ns)
{
    if (!q || !ring_cfg) {
        return LIUQIN_TURNIP_ERR_INVALID_ARG;
    }

    lq_memzero(q, sizeof(*q));

    const LiuqinTurnipStatus st = liuqin_turnip_ring_init(&q->ring, ring_cfg);
    if (st != LIUQIN_TURNIP_OK) {
        return st;
    }

    q->gpu_state          = LIUQIN_GPU_STATE_READY;
    q->default_timeout_ns = (default_timeout_ns != 0ULL)
                                ? default_timeout_ns
                                : LIUQIN_TURNIP_DEFAULT_TIMEOUT_NS;
    q->watchdog_stall_ns  = (watchdog_stall_ns != 0ULL)
                                ? watchdog_stall_ns
                                : LIUQIN_TURNIP_DEFAULT_STALL_NS;
    if (q->watchdog_stall_ns > q->default_timeout_ns) {
        q->watchdog_stall_ns = q->default_timeout_ns;
    }
    q->next_fence       = 1ULL;
    q->next_hw_seq      = 1ULL;
    q->next_enqueue_seq = 1ULL;
    q->next_ctx_id      = 1u;
    return LIUQIN_TURNIP_OK;
}

LiuqinTurnipStatus liuqin_turnip_ctx_create(LiuqinTurnipQueue *q,
                                            uint32_t pid,
                                            LiuqinTurnipPriority priority,
                                            uint32_t *out_ctx_id)
{
    if (!q || !out_ctx_id || q->gpu_state == LIUQIN_GPU_STATE_UNINIT) {
        return LIUQIN_TURNIP_ERR_INVALID_ARG;
    }
    if ((uint32_t)priority >= LIUQIN_TURNIP_PRIO_COUNT) {
        return LIUQIN_TURNIP_ERR_INVALID_ARG;
    }

    for (uint32_t i = 0u; i < LIUQIN_TURNIP_MAX_CONTEXTS; ++i) {
        if (!q->contexts[i].active) {
            lq_memzero(&q->contexts[i], sizeof(q->contexts[i]));
            if (q->next_ctx_id == 0u) {
                q->next_ctx_id = 1u;
            }
            q->contexts[i].ctx_id   = q->next_ctx_id++;
            q->contexts[i].pid      = pid;
            q->contexts[i].priority = priority;
            q->contexts[i].active   = true;
            q->active_contexts++;
            *out_ctx_id = q->contexts[i].ctx_id;
            return LIUQIN_TURNIP_OK;
        }
    }
    return LIUQIN_TURNIP_ERR_QUEUE_FULL;
}

LiuqinTurnipStatus liuqin_turnip_ctx_destroy(LiuqinTurnipQueue *q,
                                             uint32_t ctx_id)
{
    if (!q || q->gpu_state == LIUQIN_GPU_STATE_UNINIT) {
        return LIUQIN_TURNIP_ERR_INVALID_ARG;
    }
    LiuqinTurnipContext *ctx = find_ctx_mut(q, ctx_id);
    if (!ctx) {
        return LIUQIN_TURNIP_ERR_NO_CONTEXT;
    }

    /* Drop any pending submissions belonging to the destroyed context */
    for (uint32_t i = 0u; i < LIUQIN_TURNIP_MAX_PENDING; ++i) {
        if (q->pending[i].occupied && q->pending[i].ctx_id == ctx_id) {
            lq_memzero(&q->pending[i], sizeof(q->pending[i]));
            if (q->pending_count > 0u) {
                q->pending_count--;
            }
        }
    }

    ctx->active = false;
    if (q->active_contexts > 0u) {
        q->active_contexts--;
    }
    return LIUQIN_TURNIP_OK;
}

const LiuqinTurnipContext *liuqin_turnip_ctx_find(const LiuqinTurnipQueue *q,
                                                 uint32_t ctx_id)
{
    if (!q || ctx_id == 0u) {
        return NULL;
    }
    for (uint32_t i = 0u; i < LIUQIN_TURNIP_MAX_CONTEXTS; ++i) {
        if (q->contexts[i].active && q->contexts[i].ctx_id == ctx_id) {
            return &q->contexts[i];
        }
    }
    return NULL;
}

bool liuqin_turnip_queue_fence_signaled(const LiuqinTurnipQueue *q,
                                        uint64_t fence)
{
    if (!q || q->gpu_state == LIUQIN_GPU_STATE_UNINIT) {
        return false;
    }
    if (fence == 0ULL) {
        return true;
    }
    if (fence >= q->next_fence) {
        return false;
    }
    for (uint32_t i = 0u; i < LIUQIN_TURNIP_MAX_PENDING; ++i) {
        if (q->pending[i].occupied && q->pending[i].fence == fence) {
            return false;
        }
    }
    for (uint32_t i = 0u; i < LIUQIN_TURNIP_MAX_INFLIGHT; ++i) {
        if (q->inflight[i].occupied && q->inflight[i].fence == fence) {
            return false;
        }
    }
    return true;
}

LiuqinTurnipStatus liuqin_turnip_queue_submit(LiuqinTurnipQueue *q,
                                              const LiuqinTurnipSubmitReq *req,
                                              uint64_t now_ns,
                                              uint64_t *out_fence)
{
    if (!q || !req || !out_fence) {
        return LIUQIN_TURNIP_ERR_INVALID_ARG;
    }
    *out_fence = 0ULL;

    if (q->gpu_state == LIUQIN_GPU_STATE_UNINIT) {
        return LIUQIN_TURNIP_ERR_STATE;
    }
    if (q->gpu_state == LIUQIN_GPU_STATE_FAULTED) {
        return LIUQIN_TURNIP_ERR_FAULTED;
    }
    if (q->gpu_state == LIUQIN_GPU_STATE_HUNG) {
        return LIUQIN_TURNIP_ERR_GPU_HUNG;
    }
    if (q->gpu_state == LIUQIN_GPU_STATE_RESETTING) {
        return LIUQIN_TURNIP_ERR_RECOVERY;
    }
    if ((req->flags & ~LIUQIN_SUBMIT_FLAG_KNOWN_MASK) != 0u) {
        return LIUQIN_TURNIP_ERR_INVALID_ARG;
    }

    LiuqinTurnipContext *ctx = find_ctx_mut(q, req->ctx_id);
    if (!ctx) {
        return LIUQIN_TURNIP_ERR_NO_CONTEXT;
    }
    if (ctx->banned) {
        return LIUQIN_TURNIP_ERR_CTX_BANNED;
    }

    /* Validate wait_fence does not point into an unallocated future fence */
    if (req->wait_fence >= q->next_fence) {
        return LIUQIN_TURNIP_ERR_INVALID_FENCE;
    }

    /* Strict SMMU 4 KiB IOVA bounds, alignment, and non-overlap validation */
    const LiuqinTurnipStatus ib_st =
        liuqin_turnip_validate_ib_list(&q->ring, req->ibs, req->ib_count);
    if (ib_st != LIUQIN_TURNIP_OK) {
        return ib_st;
    }

    /* Find a free pending slot */
    LiuqinTurnipPendingJob *slot = NULL;
    for (uint32_t i = 0u; i < LIUQIN_TURNIP_MAX_PENDING; ++i) {
        if (!q->pending[i].occupied) {
            slot = &q->pending[i];
            break;
        }
    }
    if (!slot) {
        return LIUQIN_TURNIP_ERR_QUEUE_FULL;
    }

    lq_memzero(slot, sizeof(*slot));
    slot->occupied       = true;
    slot->ctx_id         = ctx->ctx_id;
    slot->priority       = ctx->priority;
    slot->fence          = q->next_fence++;
    slot->wait_fence     = req->wait_fence;
    slot->enqueue_seq    = q->next_enqueue_seq++;
    slot->submit_time_ns = now_ns;
    slot->timeout_ns     = (req->timeout_ns != 0ULL) ? req->timeout_ns : q->default_timeout_ns;
    slot->flags          = req->flags;
    slot->ib_count       = req->ib_count;
    for (uint32_t i = 0u; i < req->ib_count; ++i) {
        slot->ibs[i] = req->ibs[i];
    }

    q->pending_count++;
    ctx->submitted_count++;
    ctx->last_fence = slot->fence;
    *out_fence = slot->fence;
    return LIUQIN_TURNIP_OK;
}

LiuqinTurnipStatus liuqin_turnip_queue_dispatch_one(LiuqinTurnipQueue *q,
                                                    uint64_t now_ns,
                                                    uint64_t *out_dispatched_fence,
                                                    uint64_t *out_hw_seq,
                                                    uint32_t *out_new_wptr)
{
    if (!q) {
        return LIUQIN_TURNIP_ERR_INVALID_ARG;
    }
    if (out_dispatched_fence) {
        *out_dispatched_fence = 0ULL;
    }
    if (out_hw_seq) {
        *out_hw_seq = 0ULL;
    }
    if (out_new_wptr) {
        *out_new_wptr = q->ring.rb_wptr;
    }

    if (q->gpu_state == LIUQIN_GPU_STATE_UNINIT) {
        return LIUQIN_TURNIP_ERR_STATE;
    }
    if (q->gpu_state == LIUQIN_GPU_STATE_FAULTED) {
        return LIUQIN_TURNIP_ERR_FAULTED;
    }
    if (q->gpu_state == LIUQIN_GPU_STATE_HUNG) {
        return LIUQIN_TURNIP_ERR_GPU_HUNG;
    }
    if (q->gpu_state == LIUQIN_GPU_STATE_RESETTING) {
        return LIUQIN_TURNIP_ERR_RECOVERY;
    }
    if (q->pending_count == 0u) {
        return LIUQIN_TURNIP_OK;
    }
    if (q->inflight_count >= LIUQIN_TURNIP_MAX_INFLIGHT) {
        return LIUQIN_TURNIP_ERR_QUEUE_FULL;
    }

    /* Select highest-priority ready job (HIGH=0 -> NORMAL=1 -> LOW=2, FIFO within priority) */
    int32_t best_idx = -1;
    for (uint32_t i = 0u; i < LIUQIN_TURNIP_MAX_PENDING; ++i) {
        const LiuqinTurnipPendingJob *cand = &q->pending[i];
        if (!cand->occupied) {
            continue;
        }
        if (!liuqin_turnip_queue_fence_signaled(q, cand->wait_fence)) {
            continue; /* Timeline dependency not yet signaled */
        }
        if (best_idx < 0) {
            best_idx = (int32_t)i;
        } else {
            const LiuqinTurnipPendingJob *cur = &q->pending[best_idx];
            if ((uint32_t)cand->priority < (uint32_t)cur->priority ||
                (cand->priority == cur->priority && cand->enqueue_seq < cur->enqueue_seq)) {
                best_idx = (int32_t)i;
            }
        }
    }

    if (best_idx < 0) {
        return LIUQIN_TURNIP_OK; /* All pending jobs waiting on timeline fences */
    }

    LiuqinTurnipPendingJob *job = &q->pending[best_idx];

    /* Defense in depth: re-check IB validation & ring space before touching rb_wptr */
    const LiuqinTurnipStatus vst =
        liuqin_turnip_validate_ib_list(&q->ring, job->ibs, job->ib_count);
    if (vst != LIUQIN_TURNIP_OK) {
        return vst;
    }

    const uint32_t needed_dwords = compute_submit_ring_dwords(job);
    if (liuqin_turnip_ring_free_dwords(&q->ring) < needed_dwords) {
        return LIUQIN_TURNIP_ERR_RING_FULL;
    }

    /* Reserve an in-flight tracking slot */
    LiuqinTurnipInflightJob *infl = NULL;
    for (uint32_t i = 0u; i < LIUQIN_TURNIP_MAX_INFLIGHT; ++i) {
        if (!q->inflight[i].occupied) {
            infl = &q->inflight[i];
            break;
        }
    }
    if (!infl) {
        return LIUQIN_TURNIP_ERR_QUEUE_FULL;
    }

    const uint32_t start_wptr = q->ring.rb_wptr;
    const uint64_t hw_seq     = q->next_hw_seq++;

    /* Emit CP_INDIRECT_BUFFER for every IB1 (IB2s are validated and chained inside IB1) */
    for (uint32_t i = 0u; i < job->ib_count; ++i) {
        if (job->ibs[i].level == LIUQIN_IB_LEVEL_1) {
            const LiuqinTurnipStatus st = liuqin_turnip_ring_emit_ib(&q->ring, &job->ibs[i]);
            if (st != LIUQIN_TURNIP_OK) {
                return st;
            }
        }
    }

    if ((job->flags & LIUQIN_SUBMIT_FLAG_WAIT_IDLE) != 0u) {
        const LiuqinTurnipStatus st = liuqin_turnip_ring_emit_wait_for_idle(&q->ring);
        if (st != LIUQIN_TURNIP_OK) {
            return st;
        }
    }

    /* Emit CACHE_FLUSH_TS hardware event + 64-bit monotonic hw_seq fence write */
    const bool want_irq = (job->flags & LIUQIN_SUBMIT_FLAG_IRQ_NOTIFY) != 0u;
    const uint32_t seq_words[2] = {
        (uint32_t)(hw_seq & 0xFFFFFFFFULL),
        (uint32_t)(hw_seq >> 32u)
    };
    const LiuqinTurnipStatus ev_st = liuqin_turnip_ring_emit_event_write(
        &q->ring,
        LIUQIN_EVENT_CACHE_FLUSH_TS,
        want_irq,
        true,
        q->ring.fence_iova + 8ULL,
        seq_words[0]);
    if (ev_st != LIUQIN_TURNIP_OK) {
        return ev_st;
    }

    const LiuqinTurnipStatus mw_st = liuqin_turnip_ring_emit_mem_write(
        &q->ring,
        q->ring.fence_iova,
        seq_words,
        2u);
    if (mw_st != LIUQIN_TURNIP_OK) {
        return mw_st;
    }

    if (q->inflight_count == 0u) {
        q->last_progress_rptr = q->ring.rb_rptr;
        q->last_progress_ns   = now_ns;
    }

    infl->occupied         = true;
    infl->ctx_id           = job->ctx_id;
    infl->priority         = job->priority;
    infl->fence            = job->fence;
    infl->hw_seq           = hw_seq;
    infl->rb_start_wptr    = start_wptr;
    infl->rb_end_wptr      = q->ring.rb_wptr;
    infl->dispatch_time_ns = now_ns;
    infl->timeout_ns       = job->timeout_ns;

    q->inflight_count++;
    q->last_dispatched_hw_seq = hw_seq;
    q->dispatched_by_prio[(uint32_t)job->priority]++;

    const uint64_t dispatched_fence = job->fence;
    lq_memzero(job, sizeof(*job));
    q->pending_count--;

    if (out_dispatched_fence) {
        *out_dispatched_fence = dispatched_fence;
    }
    if (out_hw_seq) {
        *out_hw_seq = hw_seq;
    }
    if (out_new_wptr) {
        *out_new_wptr = q->ring.rb_wptr;
    }
    return LIUQIN_TURNIP_OK;
}

LiuqinTurnipStatus liuqin_turnip_queue_retire(LiuqinTurnipQueue *q,
                                              uint64_t observed_hw_seq,
                                              uint32_t observed_rptr,
                                              uint64_t now_ns,
                                              uint32_t *out_retired_count)
{
    if (!q || q->gpu_state == LIUQIN_GPU_STATE_UNINIT) {
        return LIUQIN_TURNIP_ERR_INVALID_ARG;
    }
    if (out_retired_count) {
        *out_retired_count = 0u;
    }
    if (observed_rptr >= q->ring.ring_dwords) {
        return LIUQIN_TURNIP_ERR_BOUNDS;
    }
    if (observed_hw_seq > q->last_dispatched_hw_seq) {
        return LIUQIN_TURNIP_ERR_INVALID_FENCE;
    }

    const LiuqinTurnipStatus rptr_st = liuqin_turnip_ring_advance_rptr(&q->ring, observed_rptr);
    if (rptr_st != LIUQIN_TURNIP_OK) {
        return rptr_st;
    }

    if (observed_rptr != q->last_progress_rptr) {
        q->last_progress_rptr = observed_rptr;
        q->last_progress_ns   = now_ns;
    }

    uint32_t retired = 0u;
    if (observed_hw_seq > q->completed_hw_seq) {
        q->completed_hw_seq = observed_hw_seq;
        for (uint32_t i = 0u; i < LIUQIN_TURNIP_MAX_INFLIGHT; ++i) {
            if (q->inflight[i].occupied && q->inflight[i].hw_seq <= observed_hw_seq) {
                LiuqinTurnipContext *ctx = find_ctx_mut(q, q->inflight[i].ctx_id);
                if (ctx) {
                    ctx->completed_count++;
                }
                lq_memzero(&q->inflight[i], sizeof(q->inflight[i]));
                if (q->inflight_count > 0u) {
                    q->inflight_count--;
                }
                retired++;
            }
        }
        q->last_progress_rptr = observed_rptr;
        q->last_progress_ns   = now_ns;
        q->consecutive_resets = 0u;
    }

    if (out_retired_count) {
        *out_retired_count = retired;
    }
    return LIUQIN_TURNIP_OK;
}

LiuqinTurnipStatus liuqin_turnip_queue_poll_watchdog(LiuqinTurnipQueue *q,
                                                     uint64_t now_ns,
                                                     uint32_t observed_rptr,
                                                     LiuqinTurnipHangInfo *out_hang)
{
    if (!q || q->gpu_state == LIUQIN_GPU_STATE_UNINIT) {
        return LIUQIN_TURNIP_ERR_INVALID_ARG;
    }
    if (out_hang) {
        lq_memzero(out_hang, sizeof(*out_hang));
    }
    if (observed_rptr >= q->ring.ring_dwords) {
        return LIUQIN_TURNIP_ERR_BOUNDS;
    }

    if (q->gpu_state == LIUQIN_GPU_STATE_FAULTED) {
        return LIUQIN_TURNIP_ERR_FAULTED;
    }
    if (q->gpu_state == LIUQIN_GPU_STATE_RESETTING) {
        return LIUQIN_TURNIP_ERR_RECOVERY;
    }

    const LiuqinTurnipInflightJob *oldest = find_oldest_inflight(q);
    if (q->gpu_state == LIUQIN_GPU_STATE_HUNG) {
        if (out_hang) {
            out_hang->hung          = true;
            out_hang->guilty_ctx_id = oldest ? oldest->ctx_id : 0u;
            out_hang->guilty_fence  = oldest ? oldest->fence : q->last_faulted_fence;
            out_hang->guilty_hw_seq = oldest ? oldest->hw_seq : 0ULL;
            out_hang->stalled_rptr  = observed_rptr;
            out_hang->wptr          = q->ring.rb_wptr;
            out_hang->elapsed_ns    = (oldest && now_ns >= oldest->dispatch_time_ns)
                                          ? (now_ns - oldest->dispatch_time_ns)
                                          : 0ULL;
            out_hang->stall_ns      = (now_ns >= q->last_progress_ns)
                                          ? (now_ns - q->last_progress_ns)
                                          : 0ULL;
        }
        return LIUQIN_TURNIP_ERR_GPU_HUNG;
    }

    if (!oldest) {
        return LIUQIN_TURNIP_OK;
    }

    /* Forward RPTR movement proves the CP is consuming packets -> refresh watchdog */
    if (observed_rptr != q->last_progress_rptr) {
        q->last_progress_rptr = observed_rptr;
        q->last_progress_ns   = now_ns;
        (void)liuqin_turnip_ring_advance_rptr(&q->ring, observed_rptr);
        return LIUQIN_TURNIP_OK;
    }

    const uint64_t elapsed_ns = (now_ns >= oldest->dispatch_time_ns)
                                    ? (now_ns - oldest->dispatch_time_ns)
                                    : 0ULL;
    const uint64_t stall_ns   = (now_ns >= q->last_progress_ns)
                                    ? (now_ns - q->last_progress_ns)
                                    : 0ULL;

    if (elapsed_ns >= oldest->timeout_ns && stall_ns >= q->watchdog_stall_ns) {
        q->gpu_state = LIUQIN_GPU_STATE_HUNG;
        q->hang_count++;
        if (out_hang) {
            out_hang->hung          = true;
            out_hang->guilty_ctx_id = oldest->ctx_id;
            out_hang->guilty_fence  = oldest->fence;
            out_hang->guilty_hw_seq = oldest->hw_seq;
            out_hang->stalled_rptr  = observed_rptr;
            out_hang->wptr          = q->ring.rb_wptr;
            out_hang->elapsed_ns    = elapsed_ns;
            out_hang->stall_ns      = stall_ns;
        }
        return LIUQIN_TURNIP_ERR_GPU_HUNG;
    }

    return LIUQIN_TURNIP_OK;
}

LiuqinTurnipStatus liuqin_turnip_queue_begin_reset(LiuqinTurnipQueue *q,
                                                   uint32_t *out_guilty_ctx_id)
{
    if (!q) {
        return LIUQIN_TURNIP_ERR_INVALID_ARG;
    }
    if (out_guilty_ctx_id) {
        *out_guilty_ctx_id = 0u;
    }

    if (q->gpu_state == LIUQIN_GPU_STATE_FAULTED) {
        return LIUQIN_TURNIP_ERR_FAULTED;
    }
    if (q->gpu_state != LIUQIN_GPU_STATE_HUNG && q->gpu_state != LIUQIN_GPU_STATE_READY) {
        return LIUQIN_TURNIP_ERR_STATE;
    }

    const LiuqinTurnipInflightJob *oldest = find_oldest_inflight(q);
    const uint32_t guilty_ctx_id = oldest ? oldest->ctx_id : 0u;
    const uint64_t guilty_fence  = oldest ? oldest->fence : 0ULL;

    if (guilty_ctx_id != 0u) {
        LiuqinTurnipContext *gctx = find_ctx_mut(q, guilty_ctx_id);
        if (gctx) {
            gctx->guilty_resets++;
            if (gctx->guilty_resets >= LIUQIN_TURNIP_MAX_CTX_GUILTY_RESETS) {
                gctx->banned = true;
            }
        }
    }

    /* Attribute innocent resets to distinct non-guilty contexts caught in flight */
    uint32_t blamed[LIUQIN_TURNIP_MAX_INFLIGHT];
    uint32_t blamed_count = 0u;
    for (uint32_t i = 0u; i < LIUQIN_TURNIP_MAX_INFLIGHT; ++i) {
        if (!q->inflight[i].occupied) {
            continue;
        }
        const uint32_t cid = q->inflight[i].ctx_id;
        if (cid != 0u && cid != guilty_ctx_id) {
            bool seen = false;
            for (uint32_t j = 0u; j < blamed_count; ++j) {
                if (blamed[j] == cid) {
                    seen = true;
                    break;
                }
            }
            if (!seen && blamed_count < LIUQIN_TURNIP_MAX_INFLIGHT) {
                blamed[blamed_count++] = cid;
                LiuqinTurnipContext *ictx = find_ctx_mut(q, cid);
                if (ictx) {
                    ictx->innocent_resets++;
                }
            }
        }
        lq_memzero(&q->inflight[i], sizeof(q->inflight[i]));
    }
    q->inflight_count = 0u;

    /* Purge queued submissions belonging to the guilty context; preserve innocent contexts */
    if (guilty_ctx_id != 0u) {
        for (uint32_t i = 0u; i < LIUQIN_TURNIP_MAX_PENDING; ++i) {
            if (q->pending[i].occupied && q->pending[i].ctx_id == guilty_ctx_id) {
                lq_memzero(&q->pending[i], sizeof(q->pending[i]));
                if (q->pending_count > 0u) {
                    q->pending_count--;
                }
            }
        }
    }

    /* Unblock any fence waiters on aborted in-flight submissions and bump recovery epoch */
    if (q->last_dispatched_hw_seq > q->completed_hw_seq) {
        q->completed_hw_seq = q->last_dispatched_hw_seq;
    }
    if (guilty_fence != 0ULL) {
        q->last_faulted_fence = guilty_fence;
    }
    q->recovery_epoch++;
    q->gpu_state = LIUQIN_GPU_STATE_RESETTING;

    if (out_guilty_ctx_id) {
        *out_guilty_ctx_id = guilty_ctx_id;
    }
    return LIUQIN_TURNIP_OK;
}

LiuqinTurnipStatus liuqin_turnip_queue_complete_reset(LiuqinTurnipQueue *q,
                                                      uint64_t now_ns)
{
    if (!q) {
        return LIUQIN_TURNIP_ERR_INVALID_ARG;
    }
    if (q->gpu_state != LIUQIN_GPU_STATE_RESETTING) {
        return LIUQIN_TURNIP_ERR_STATE;
    }

    liuqin_turnip_ring_reset_pointers(&q->ring, true);
    q->last_progress_rptr = 0u;
    q->last_progress_ns   = now_ns;
    q->recovery_count++;
    q->consecutive_resets++;

    if (q->consecutive_resets >= LIUQIN_TURNIP_MAX_CONSECUTIVE_RESETS) {
        q->gpu_state = LIUQIN_GPU_STATE_FAULTED;
        return LIUQIN_TURNIP_ERR_FAULTED;
    }

    q->gpu_state = LIUQIN_GPU_STATE_READY;
    return LIUQIN_TURNIP_OK;
}
