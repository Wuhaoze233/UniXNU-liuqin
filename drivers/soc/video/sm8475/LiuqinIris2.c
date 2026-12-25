/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Xiaomi Pad 6 Pro (liuqin, Qualcomm SM8475 / Snapdragon 8+ Gen 1, cape)
 * Phase 5 Iris2 / VPU2 Hardware Video Codec (VideoToolbox) Kernel Driver Core.
 *
 * Pure ISO C11 implementation:
 *   - Zero dynamic memory allocation
 *   - Zero floating-point arithmetic
 *   - Zero static mutable .data / .bss
 *   - Compiles cleanly under -std=c11 -Wall -Wextra -Werror on Linux host and
 *     Apple arm64e-apple-ios27.0 (-mkernel)
 */

#include "LiuqinIris2.h"

/* Compile-time ABI checks against Qualcomm iris_hfi_queue.h */
_Static_assert(sizeof(LiuqinIris2QueueHeader) == 56u,
               "LiuqinIris2QueueHeader must match 56-byte hardware layout");
_Static_assert(sizeof(LiuqinIris2QueueTableHeader) == 456u,
               "LiuqinIris2QueueTableHeader must match 456-byte hardware layout");
_Static_assert(offsetof(LiuqinIris2QueueTableHeader, q_hdr) == 288u,
               "qhdr0_offset must be 288 bytes");

/* =========================================================================
 * Internal pure-C11 freestanding helpers (zero libc / alloc / float deps)
 * ========================================================================= */

static void lq_memzero(void *dst, size_t n)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0u; i < n; ++i) {
        p[i] = 0u;
    }
}

static void lq_memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0u; i < n; ++i) {
        d[i] = s[i];
    }
}

static size_t lq_strnlen(const char *s, size_t max_len)
{
    size_t n = 0u;
    if (!s) {
        return 0u;
    }
    while (n < max_len && s[n] != '\0') {
        n++;
    }
    return n;
}

static void lq_strlcpy(char *dst, const char *src, size_t dst_cap)
{
    if (!dst || dst_cap == 0u) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t i = 0u;
    while (i + 1u < dst_cap && src[i] != '\0') {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static bool lq_is_pow2_u32(uint32_t v)
{
    return (v != 0u) && ((v & (v - 1u)) == 0u);
}

static bool lq_align_up_u32(uint32_t v, uint32_t align, uint32_t *out)
{
    if (!out || !lq_is_pow2_u32(align)) {
        return false;
    }
    const uint32_t mask = align - 1u;
    if (v > UINT32_MAX - mask) {
        return false;
    }
    *out = (v + mask) & ~mask;
    return true;
}

static bool lq_align_up_u64(uint64_t v, uint64_t align, uint64_t *out)
{
    if (!out || align == 0ULL || (align & (align - 1ULL)) != 0ULL) {
        return false;
    }
    const uint64_t mask = align - 1ULL;
    if (v > UINT64_MAX - mask) {
        return false;
    }
    *out = (v + mask) & ~mask;
    return true;
}

static bool lq_align_up_mult_u32(uint32_t v, uint32_t mult, uint32_t *out)
{
    if (!out || mult == 0u) {
        return false;
    }
    const uint32_t rem = v % mult;
    if (rem == 0u) {
        *out = v;
        return true;
    }
    const uint32_t add = mult - rem;
    if (v > UINT32_MAX - add) {
        return false;
    }
    *out = v + add;
    return true;
}

static uint32_t lq_div_ceil_u32(uint32_t num, uint32_t den)
{
    return (num / den) + ((num % den) != 0u ? 1u : 0u);
}

static bool lq_range_within(uint64_t base, uint64_t len, uint64_t lo, uint64_t hi)
{
    if (len == 0ULL || lo >= hi) {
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

static uint16_t lq_get_le16(const uint8_t *src)
{
    return (uint16_t)((uint16_t)src[0] | ((uint16_t)src[1] << 8u));
}

static void lq_put_le32(uint8_t *dst, uint32_t v)
{
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8u) & 0xFFu);
    dst[2] = (uint8_t)((v >> 16u) & 0xFFu);
    dst[3] = (uint8_t)((v >> 24u) & 0xFFu);
}

static uint32_t lq_get_le32(const uint8_t *src)
{
    return ((uint32_t)src[0]) |
           ((uint32_t)src[1] << 8u) |
           ((uint32_t)src[2] << 16u) |
           ((uint32_t)src[3] << 24u);
}

static uint64_t lq_get_le64(const uint8_t *src)
{
    return ((uint64_t)lq_get_le32(src)) |
           ((uint64_t)lq_get_le32(src + 4u) << 32u);
}

static LiuqinIris2Status lq_mmio_rd(const LiuqinIris2MmioIo *io,
                                    uint32_t off,
                                    uint32_t *out_val)
{
    if (!io || !io->read32 || !out_val) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    if ((off & 3u) != 0u || (uint64_t)off + 4ULL > LIUQIN_IRIS2_MMIO_SIZE) {
        return LIUQIN_IRIS2_ERR_BOUNDS;
    }
    return (io->read32(io->ctx, off, out_val) == 0) ? LIUQIN_IRIS2_OK : LIUQIN_IRIS2_ERR_MMIO;
}

static LiuqinIris2Status lq_mmio_wr(const LiuqinIris2MmioIo *io,
                                    uint32_t off,
                                    uint32_t val)
{
    if (!io || !io->write32) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    if ((off & 3u) != 0u || (uint64_t)off + 4ULL > LIUQIN_IRIS2_MMIO_SIZE) {
        return LIUQIN_IRIS2_ERR_BOUNDS;
    }
    return (io->write32(io->ctx, off, val) == 0) ? LIUQIN_IRIS2_OK : LIUQIN_IRIS2_ERR_MMIO;
}

static void lq_mmio_delay(const LiuqinIris2MmioIo *io, uint32_t us)
{
    if (io && io->delay_us && us > 0u) {
        io->delay_us(io->ctx, us);
    }
}

/* =========================================================================
 * Hardware & Firmware Validation + MMIO Register Sequences
 * ========================================================================= */

void liuqin_iris2_default_hw_config(LiuqinIris2HwConfig *out_cfg)
{
    if (!out_cfg) {
        return;
    }
    lq_memzero(out_cfg, sizeof(*out_cfg));
    out_cfg->mmio_base       = LIUQIN_IRIS2_MMIO_BASE;
    out_cfg->mmio_size       = LIUQIN_IRIS2_MMIO_SIZE;
    out_cfg->pas_id          = LIUQIN_IRIS2_PAS_ID;
    out_cfg->carveout_base   = LIUQIN_IRIS2_VIDEO_MEM_BASE;
    out_cfg->carveout_size   = LIUQIN_IRIS2_VIDEO_MEM_SIZE;
    out_cfg->fw_image_size   = 0x00300000u; /* ~3 MiB nominal vpu20_4v.mbn footprint */
    out_cfg->smmu_sid_nonsec = LIUQIN_IRIS2_SMMU_SID_NONSEC;
    out_cfg->smmu_sid_cp     = LIUQIN_IRIS2_SMMU_SID_CP;
    out_cfg->smmu_smr_mask   = LIUQIN_IRIS2_SMMU_SMR_MASK;
    out_cfg->iova_base       = LIUQIN_IRIS2_IOVA_BASE;
    out_cfg->iova_limit      = LIUQIN_IRIS2_IOVA_LIMIT;
    out_cfg->qtbl_iova       = 0x01000000ULL;
    out_cfg->sfr_iova        = 0x01400000ULL;
}

LiuqinIris2Status liuqin_iris2_validate_hw_config(const LiuqinIris2HwConfig *cfg)
{
    if (!cfg) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }

    /* 1. Exact SM8475 video-codec@aa00000 MMIO base & size */
    if (cfg->mmio_base != LIUQIN_IRIS2_MMIO_BASE ||
        cfg->mmio_size < LIUQIN_IRIS2_MMIO_SIZE) {
        return LIUQIN_IRIS2_ERR_BOUNDS;
    }

    /* 2. TrustZone PIL PAS_ID = 9 */
    if (cfg->pas_id != LIUQIN_IRIS2_PAS_ID) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }

    /* 3. video_mem carveout alignment & containment within HyperOS 3 PIL Reserved */
    if ((cfg->carveout_base & LIUQIN_IRIS2_SMMU_PAGE_MASK) != 0ULL ||
        (cfg->carveout_size & LIUQIN_IRIS2_SMMU_PAGE_MASK) != 0ULL) {
        return LIUQIN_IRIS2_ERR_UNALIGNED;
    }
    if (cfg->carveout_size < LIUQIN_IRIS2_VIDEO_MEM_MIN_SIZE) {
        return LIUQIN_IRIS2_ERR_BOUNDS;
    }
    if (!lq_range_within(cfg->carveout_base,
                         cfg->carveout_size,
                         LIUQIN_IRIS2_PIL_WINDOW_BASE,
                         LIUQIN_IRIS2_PIL_WINDOW_BASE + LIUQIN_IRIS2_PIL_WINDOW_SIZE)) {
        return LIUQIN_IRIS2_ERR_BOUNDS;
    }
    if (cfg->fw_image_size == 0u || (uint64_t)cfg->fw_image_size > cfg->carveout_size) {
        return LIUQIN_IRIS2_ERR_BAD_FIRMWARE;
    }

    /* 4. apps_smmu SIDs & SMR mask */
    if (cfg->smmu_sid_nonsec == 0u || cfg->smmu_sid_cp == 0u ||
        cfg->smmu_sid_nonsec == cfg->smmu_sid_cp ||
        cfg->smmu_smr_mask != LIUQIN_IRIS2_SMMU_SMR_MASK) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }

    /* 5. VPU 32-bit IOVA aperture & IFACEQ / SFR alignment */
    if ((cfg->iova_base & LIUQIN_IRIS2_SMMU_PAGE_MASK) != 0ULL ||
        (cfg->iova_limit & LIUQIN_IRIS2_SMMU_PAGE_MASK) != 0ULL) {
        return LIUQIN_IRIS2_ERR_UNALIGNED;
    }
    if (cfg->iova_base == 0ULL || cfg->iova_base >= cfg->iova_limit ||
        cfg->iova_limit > LIUQIN_IRIS2_IOVA_LIMIT) {
        return LIUQIN_IRIS2_ERR_IOVA;
    }

    if (cfg->qtbl_iova == 0ULL ||
        (cfg->qtbl_iova & LIUQIN_IRIS2_SMMU_PAGE_MASK) != 0ULL) {
        return LIUQIN_IRIS2_ERR_UNALIGNED;
    }
    if (!lq_range_within(cfg->qtbl_iova, LIUQIN_IRIS2_SMMU_PAGE_SIZE,
                         cfg->iova_base, cfg->iova_limit)) {
        return LIUQIN_IRIS2_ERR_IOVA;
    }

    if (cfg->sfr_iova != 0ULL) {
        if ((cfg->sfr_iova & LIUQIN_IRIS2_SMMU_PAGE_MASK) != 0ULL) {
            return LIUQIN_IRIS2_ERR_UNALIGNED;
        }
        if (!lq_range_within(cfg->sfr_iova, LIUQIN_IRIS2_SFR_SIZE,
                             cfg->iova_base, cfg->iova_limit)) {
            return LIUQIN_IRIS2_ERR_IOVA;
        }
        if (lq_ranges_overlap(cfg->qtbl_iova, LIUQIN_IRIS2_SMMU_PAGE_SIZE,
                              cfg->sfr_iova, LIUQIN_IRIS2_SFR_SIZE)) {
            return LIUQIN_IRIS2_ERR_OVERLAP;
        }
    }

    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_validate_firmware_image(const uint8_t *fw_bytes,
                                                       size_t fw_len,
                                                       uint64_t carveout_size)
{
    if (!fw_bytes || fw_len < 52u || carveout_size < LIUQIN_IRIS2_VIDEO_MEM_MIN_SIZE) {
        return LIUQIN_IRIS2_ERR_BAD_FIRMWARE;
    }
    if ((uint64_t)fw_len > carveout_size) {
        return LIUQIN_IRIS2_ERR_BOUNDS;
    }

    /* Validate ELF magic (\x7FELF), class (ELF32/ELF64), little-endian, version */
    if (fw_bytes[0] != 0x7Fu || fw_bytes[1] != (uint8_t)'E' ||
        fw_bytes[2] != (uint8_t)'L' || fw_bytes[3] != (uint8_t)'F') {
        return LIUQIN_IRIS2_ERR_BAD_FIRMWARE;
    }
    const uint8_t elf_class = fw_bytes[4];
    const uint8_t elf_data  = fw_bytes[5];
    const uint8_t elf_ver   = fw_bytes[6];
    if ((elf_class != 1u && elf_class != 2u) || elf_data != 1u || elf_ver != 1u) {
        return LIUQIN_IRIS2_ERR_BAD_FIRMWARE;
    }

    uint64_t phoff = 0ULL;
    uint16_t phentsize = 0u;
    uint16_t phnum = 0u;
    if (elf_class == 1u) {
        phoff     = (uint64_t)lq_get_le32(fw_bytes + 28u);
        phentsize = lq_get_le16(fw_bytes + 42u);
        phnum     = lq_get_le16(fw_bytes + 44u);
        if (phentsize < 32u || phnum == 0u) {
            return LIUQIN_IRIS2_ERR_BAD_FIRMWARE;
        }
    } else {
        if (fw_len < 64u) {
            return LIUQIN_IRIS2_ERR_BAD_FIRMWARE;
        }
        phoff     = lq_get_le64(fw_bytes + 32u);
        phentsize = lq_get_le16(fw_bytes + 54u);
        phnum     = lq_get_le16(fw_bytes + 56u);
        if (phentsize < 56u || phnum == 0u) {
            return LIUQIN_IRIS2_ERR_BAD_FIRMWARE;
        }
    }

    const uint64_t pht_bytes = (uint64_t)phentsize * (uint64_t)phnum;
    if (phoff > (uint64_t)fw_len || pht_bytes > ((uint64_t)fw_len - phoff)) {
        return LIUQIN_IRIS2_ERR_BAD_FIRMWARE;
    }

    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_hw_setup_ifaceq_and_boot(const LiuqinIris2MmioIo *io,
                                                        const LiuqinIris2HwConfig *cfg,
                                                        uint32_t total_queue_bytes,
                                                        uint32_t max_poll_iters,
                                                        uint32_t *out_hw_version,
                                                        uint32_t *out_ctrl_status)
{
    if (!io || !io->read32 || !io->write32 || !cfg || max_poll_iters == 0u) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    LiuqinIris2Status st = liuqin_iris2_validate_hw_config(cfg);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    if (total_queue_bytes == 0u || (total_queue_bytes & LIUQIN_IRIS2_SMMU_PAGE_MASK) != 0u) {
        return LIUQIN_IRIS2_ERR_UNALIGNED;
    }
    if (!lq_range_within(cfg->qtbl_iova, total_queue_bytes, cfg->iova_base, cfg->iova_limit)) {
        return LIUQIN_IRIS2_ERR_IOVA;
    }
    if (cfg->sfr_iova != 0ULL &&
        lq_ranges_overlap(cfg->qtbl_iova, total_queue_bytes,
                          cfg->sfr_iova, LIUQIN_IRIS2_SFR_SIZE)) {
        return LIUQIN_IRIS2_ERR_OVERLAP;
    }

    uint32_t uc_size = 0u;
    if (total_queue_bytes > UINT32_MAX - LIUQIN_IRIS2_SFR_SIZE ||
        !lq_align_up_u32(total_queue_bytes + LIUQIN_IRIS2_SFR_SIZE,
                         LIUQIN_IRIS2_UC_REGION_ALIGN, &uc_size)) {
        return LIUQIN_IRIS2_ERR_BOUNDS;
    }

    /* 1. Read hardware version */
    uint32_t hw_ver = 0u;
    st = lq_mmio_rd(io, LIUQIN_IRIS2_REG_WRAPPER_HW_VERSION, &hw_ver);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    if (out_hw_version) {
        *out_hw_version = hw_ver;
    }

    /* 2. SM8450/SM8475 preset register (iris_set_sm8550_preset_registers) */
    st = lq_mmio_wr(io, LIUQIN_IRIS2_REG_WRAPPER_PRESET_SM8450, 0x0u);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }

    /* 3. Unmask A2H CPU and watchdog interrupts in WRAPPER_INTR_MASK */
    uint32_t mask_val = 0u;
    st = lq_mmio_rd(io, LIUQIN_IRIS2_REG_WRAPPER_INTR_MASK, &mask_val);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    mask_val &= ~(LIUQIN_IRIS2_INTR_A2HWD_BIT | LIUQIN_IRIS2_INTR_A2H_BIT);
    st = lq_mmio_wr(io, LIUQIN_IRIS2_REG_WRAPPER_INTR_MASK, mask_val);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }

    /* 4. Program UC_REGION, QTBL_ADDR, QTBL_INFO, and SFR_ADDR */
    st = lq_mmio_wr(io, LIUQIN_IRIS2_REG_UC_REGION_ADDR, (uint32_t)cfg->qtbl_iova);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    st = lq_mmio_wr(io, LIUQIN_IRIS2_REG_UC_REGION_SIZE, uc_size);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    st = lq_mmio_wr(io, LIUQIN_IRIS2_REG_QTBL_ADDR, (uint32_t)cfg->qtbl_iova);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    st = lq_mmio_wr(io, LIUQIN_IRIS2_REG_QTBL_INFO, LIUQIN_IRIS2_QTBL_ENABLE);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    if (cfg->sfr_iova != 0ULL) {
        const uint32_t sfr_reg = (uint32_t)cfg->sfr_iova + LIUQIN_IRIS2_VIDEO_ARCH_LX;
        st = lq_mmio_wr(io, LIUQIN_IRIS2_REG_SFR_ADDR, sfr_reg);
        if (st != LIUQIN_IRIS2_OK) {
            return st;
        }
    }

    /* 5. Kick firmware boot & poll CTRL_STATUS (iris_vpu_boot_firmware) */
    st = lq_mmio_wr(io, LIUQIN_IRIS2_REG_CTRL_INIT, LIUQIN_IRIS2_CTRL_INIT_START);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    st = lq_mmio_wr(io, LIUQIN_IRIS2_REG_CPU_CS_SCIACMDARG3, 0x1u);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }

    uint32_t ctrl_status = 0u;
    bool booted = false;
    for (uint32_t iter = 0u; iter < max_poll_iters; ++iter) {
        st = lq_mmio_rd(io, LIUQIN_IRIS2_REG_CTRL_STATUS, &ctrl_status);
        if (st != LIUQIN_IRIS2_OK) {
            return st;
        }
        const uint32_t err_bits = ctrl_status & LIUQIN_IRIS2_CTRL_STATUS_ERROR_MASK;
        if (err_bits == LIUQIN_IRIS2_CTRL_STATUS_ERR_UC_REGION) {
            if (out_ctrl_status) {
                *out_ctrl_status = ctrl_status;
            }
            return LIUQIN_IRIS2_ERR_UC_REGION;
        }
        if (err_bits != 0u) {
            if (out_ctrl_status) {
                *out_ctrl_status = ctrl_status;
            }
            return LIUQIN_IRIS2_ERR_FW_BOOT;
        }
        if ((ctrl_status & LIUQIN_IRIS2_CTRL_STATUS_INIT_DONE) != 0u) {
            booted = true;
            break;
        }
        lq_mmio_delay(io, 50u);
    }

    if (out_ctrl_status) {
        *out_ctrl_status = ctrl_status;
    }
    if (!booted) {
        return LIUQIN_IRIS2_ERR_TIMEOUT;
    }

    /* 6. Enable host-to-Xtensa interrupt and clear RPMh mask */
    st = lq_mmio_wr(io, LIUQIN_IRIS2_REG_CPU_CS_H2XSOFTINTEN,
                    LIUQIN_IRIS2_HOST2XTENSA_INTR_ENABLE);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    st = lq_mmio_wr(io, LIUQIN_IRIS2_REG_CPU_CS_X2RPMH, 0x0u);
    return st;
}

LiuqinIris2Status liuqin_iris2_hw_ring_doorbell(const LiuqinIris2MmioIo *io)
{
    return lq_mmio_wr(io, LIUQIN_IRIS2_REG_CPU_IC_SOFTINT,
                      LIUQIN_IRIS2_CPU_IC_SOFTINT_H2A_BIT);
}

LiuqinIris2Status liuqin_iris2_hw_service_irq(const LiuqinIris2MmioIo *io,
                                              uint32_t *out_intr_status,
                                              bool *out_watchdog)
{
    uint32_t status = 0u;
    LiuqinIris2Status st = lq_mmio_rd(io, LIUQIN_IRIS2_REG_WRAPPER_INTR_STATUS, &status);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    st = lq_mmio_wr(io, LIUQIN_IRIS2_REG_CPU_CS_A2HSOFTINTCLR,
                    LIUQIN_IRIS2_CLEAR_XTENSA2HOST_INTR);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    if (out_intr_status) {
        *out_intr_status = status;
    }
    if (out_watchdog) {
        *out_watchdog = (status & LIUQIN_IRIS2_INTR_A2HWD_BIT) != 0u;
    }
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_hw_power_collapse_prep(const LiuqinIris2MmioIo *io,
                                                      uint32_t max_poll_iters)
{
    if (!io || !io->read32 || !io->write32 || max_poll_iters == 0u) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }

    uint32_t ctrl_st = 0u;
    uint32_t wfi_st  = 0u;
    LiuqinIris2Status st = lq_mmio_rd(io, LIUQIN_IRIS2_REG_CTRL_STATUS, &ctrl_st);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    st = lq_mmio_rd(io, LIUQIN_IRIS2_REG_WRAPPER_TZ_CPU_STATUS, &wfi_st);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    const bool pc_ready = (ctrl_st & LIUQIN_IRIS2_CTRL_STATUS_PC_READY) != 0u;
    const bool idle_ok  = (ctrl_st & LIUQIN_IRIS2_CTRL_STATUS_IDLE_MSG) != 0u;
    const bool wfi_ok   = (wfi_st & LIUQIN_IRIS2_TZ_CPU_WFI_BIT) != 0u;
    if (!pc_ready && (!idle_ok || !wfi_ok)) {
        return LIUQIN_IRIS2_ERR_STATE;
    }

    /* Mask Tensilica RPMh signal and enter AON / CPU / Debug NoC LPI */
    st = lq_mmio_wr(io, LIUQIN_IRIS2_REG_CPU_CS_X2RPMH,
                    LIUQIN_IRIS2_X2RPMH_MSK_TENSILICA | LIUQIN_IRIS2_X2RPMH_MSK_CORE_PWR_ON);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }

    st = lq_mmio_wr(io, LIUQIN_IRIS2_REG_AON_MVP_NOC_LPI_CTRL, LIUQIN_IRIS2_LPI_REQ_POWER_DOWN);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    bool done = false;
    for (uint32_t i = 0u; i < max_poll_iters; ++i) {
        uint32_t v = 0u;
        st = lq_mmio_rd(io, LIUQIN_IRIS2_REG_AON_MVP_NOC_LPI_STATUS, &v);
        if (st != LIUQIN_IRIS2_OK) {
            return st;
        }
        if ((v & LIUQIN_IRIS2_LPI_STATUS_DONE) != 0u) {
            done = true;
            break;
        }
        lq_mmio_delay(io, 200u);
    }
    if (!done) {
        return LIUQIN_IRIS2_ERR_TIMEOUT;
    }

    st = lq_mmio_wr(io, LIUQIN_IRIS2_REG_WRAPPER_CPU_NOC_LPI_CTRL, LIUQIN_IRIS2_LPI_REQ_POWER_DOWN);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    done = false;
    for (uint32_t i = 0u; i < max_poll_iters; ++i) {
        uint32_t v = 0u;
        st = lq_mmio_rd(io, LIUQIN_IRIS2_REG_WRAPPER_CPU_NOC_LPI_STATUS, &v);
        if (st != LIUQIN_IRIS2_OK) {
            return st;
        }
        if ((v & LIUQIN_IRIS2_LPI_STATUS_DONE) != 0u) {
            done = true;
            break;
        }
        lq_mmio_delay(io, 200u);
    }
    if (!done) {
        return LIUQIN_IRIS2_ERR_TIMEOUT;
    }

    st = lq_mmio_wr(io, LIUQIN_IRIS2_REG_WRAPPER_DBG_LPI_CTRL, 0x0u);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    done = false;
    for (uint32_t i = 0u; i < max_poll_iters; ++i) {
        uint32_t v = 0u;
        st = lq_mmio_rd(io, LIUQIN_IRIS2_REG_WRAPPER_DBG_LPI_STATUS, &v);
        if (st != LIUQIN_IRIS2_OK) {
            return st;
        }
        if (v == 0u) {
            done = true;
            break;
        }
        lq_mmio_delay(io, 200u);
    }
    if (!done) {
        return LIUQIN_IRIS2_ERR_TIMEOUT;
    }

    st = lq_mmio_wr(io, LIUQIN_IRIS2_REG_WRAPPER_TZ_CTL_AXI_CLK,
                    LIUQIN_IRIS2_TZ_CTL_AXI_CLK_HALT | LIUQIN_IRIS2_TZ_CTL_CLK_HALT);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    st = lq_mmio_wr(io, LIUQIN_IRIS2_REG_WRAPPER_TZ_QNS4PDX_RESET, LIUQIN_IRIS2_TZ_RESET_HIGH);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    st = lq_mmio_wr(io, LIUQIN_IRIS2_REG_WRAPPER_TZ_QNS4PDX_RESET, 0x0u);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    return lq_mmio_wr(io, LIUQIN_IRIS2_REG_WRAPPER_TZ_CTL_AXI_CLK, 0x0u);
}

LiuqinIris2Status liuqin_iris2_hw_soft_reset(const LiuqinIris2MmioIo *io,
                                             uint32_t max_poll_iters)
{
    if (!io || !io->read32 || !io->write32 || max_poll_iters == 0u) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    (void)max_poll_iters;

    LiuqinIris2Status st = lq_mmio_wr(io, LIUQIN_IRIS2_REG_CPU_CS_AHB_BRIDGE_RESET,
                                      LIUQIN_IRIS2_CORE_BRIDGE_SW_RESET |
                                      LIUQIN_IRIS2_CORE_BRIDGE_HW_RESET_DIS);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    st = lq_mmio_wr(io, LIUQIN_IRIS2_REG_CPU_CS_AHB_BRIDGE_RESET,
                    LIUQIN_IRIS2_CORE_BRIDGE_HW_RESET_DIS);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    st = lq_mmio_wr(io, LIUQIN_IRIS2_REG_CPU_CS_AHB_BRIDGE_RESET, 0x0u);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    st = lq_mmio_wr(io, LIUQIN_IRIS2_REG_WRAPPER_TZ_QNS4PDX_RESET, LIUQIN_IRIS2_TZ_RESET_HIGH);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    st = lq_mmio_wr(io, LIUQIN_IRIS2_REG_WRAPPER_TZ_QNS4PDX_RESET, 0x0u);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    return lq_mmio_wr(io, LIUQIN_IRIS2_REG_CPU_CS_A2HSOFTINTCLR,
                      LIUQIN_IRIS2_CLEAR_XTENSA2HOST_INTR);
}

/* =========================================================================
 * HFI v6 Shared-Memory Queue Table (IFACEQ)
 * ========================================================================= */

size_t liuqin_iris2_ifaceq_required_bytes(uint32_t per_queue_bytes)
{
    if (!lq_is_pow2_u32(per_queue_bytes) ||
        per_queue_bytes < LIUQIN_IRIS2_MIN_QUEUE_BYTES ||
        per_queue_bytes > LIUQIN_IRIS2_MAX_QUEUE_BYTES) {
        return 0u;
    }
    const uint64_t raw = (uint64_t)sizeof(LiuqinIris2QueueTableHeader) +
                         ((uint64_t)per_queue_bytes * (uint64_t)LIUQIN_IRIS2_Q_COUNT);
    uint64_t aligned = 0ULL;
    if (!lq_align_up_u64(raw, LIUQIN_IRIS2_SMMU_PAGE_SIZE, &aligned)) {
        return 0u;
    }
    return (size_t)aligned;
}

static void lq_ifaceq_init_headers(LiuqinIris2IfaceQueues *ifq)
{
    static const char qtbl_name[] = "iris-hfi-queues";
    LiuqinIris2QueueTableHeader *tbl = ifq->qtbl;

    lq_memzero(tbl, sizeof(*tbl));
    tbl->version      = 0u;
    tbl->size         = (uint32_t)sizeof(LiuqinIris2QueueTableHeader);
    tbl->qhdr0_offset = (uint32_t)offsetof(LiuqinIris2QueueTableHeader, q_hdr);
    tbl->qhdr_size    = (uint32_t)sizeof(LiuqinIris2QueueHeader);
    tbl->num_q        = LIUQIN_IRIS2_Q_COUNT;
    tbl->num_active_q = LIUQIN_IRIS2_Q_COUNT;
    tbl->device_addr  = ifq->qtbl_iova;
    lq_strlcpy(tbl->name, qtbl_name, sizeof(tbl->name));

    for (uint32_t qid = 0u; qid < LIUQIN_IRIS2_Q_COUNT; ++qid) {
        const uint32_t off = (uint32_t)sizeof(LiuqinIris2QueueTableHeader) +
                             (qid * ifq->per_queue_bytes);
        LiuqinIris2QueueHeader *hdr = &tbl->q_hdr[qid];
        hdr->status        = 0x1u;
        hdr->start_addr    = (uint32_t)(ifq->qtbl_iova + (uint64_t)off);
        hdr->queue_type    = (uint16_t)qid;
        hdr->header_type   = (uint16_t)LIUQIN_HFI_IFACEQ_DFLT_QHDR;
        hdr->q_size        = ifq->per_queue_bytes / 4u;
        hdr->pkt_size      = 0u; /* variable-size HFI packets */
        hdr->pkt_drop_cnt  = 0u;
        hdr->rx_wm         = 1u;
        hdr->tx_wm         = 1u;
        hdr->rx_req        = (qid == LIUQIN_IRIS2_Q_DBG) ? 0u : 1u;
        hdr->tx_req        = 0u;
        hdr->rx_irq_status = 0u;
        hdr->tx_irq_status = 0u;
        hdr->read_idx      = 0u;
        hdr->write_idx     = 0u;

        ifq->q[qid].qhdr            = hdr;
        ifq->q[qid].ring_cpu        = ifq->backing_cpu + off;
        ifq->q[qid].ring_iova       = ifq->qtbl_iova + (uint64_t)off;
        ifq->q[qid].ring_bytes      = ifq->per_queue_bytes;
        ifq->q[qid].packets_written = 0ULL;
        ifq->q[qid].packets_read    = 0ULL;
        ifq->q[qid].wrap_count      = 0ULL;
    }
}

LiuqinIris2Status liuqin_iris2_ifaceq_init(LiuqinIris2IfaceQueues *ifq,
                                           void *backing_mem,
                                           size_t backing_bytes,
                                           uint64_t qtbl_iova,
                                           uint32_t per_queue_bytes)
{
    if (!ifq || !backing_mem) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    if ((((uintptr_t)backing_mem) & 7u) != 0u) {
        return LIUQIN_IRIS2_ERR_UNALIGNED;
    }
    if (qtbl_iova == 0ULL || (qtbl_iova & LIUQIN_IRIS2_SMMU_PAGE_MASK) != 0ULL) {
        return LIUQIN_IRIS2_ERR_UNALIGNED;
    }
    const size_t required = liuqin_iris2_ifaceq_required_bytes(per_queue_bytes);
    if (required == 0u || backing_bytes < required) {
        return LIUQIN_IRIS2_ERR_BOUNDS;
    }
    if (qtbl_iova > LIUQIN_IRIS2_IOVA_LIMIT ||
        (uint64_t)required > (LIUQIN_IRIS2_IOVA_LIMIT - qtbl_iova)) {
        return LIUQIN_IRIS2_ERR_IOVA;
    }

    lq_memzero(ifq, sizeof(*ifq));
    lq_memzero(backing_mem, required);

    ifq->qtbl               = (LiuqinIris2QueueTableHeader *)backing_mem;
    ifq->backing_cpu        = (uint8_t *)backing_mem;
    ifq->backing_bytes      = backing_bytes;
    ifq->qtbl_iova          = qtbl_iova;
    ifq->per_queue_bytes    = per_queue_bytes;
    ifq->total_mapped_bytes = (uint32_t)required;

    lq_ifaceq_init_headers(ifq);
    ifq->initialized = true;
    return LIUQIN_IRIS2_OK;
}

void liuqin_iris2_ifaceq_reset(LiuqinIris2IfaceQueues *ifq)
{
    if (!ifq || !ifq->initialized || !ifq->backing_cpu) {
        return;
    }
    lq_memzero(ifq->backing_cpu, ifq->total_mapped_bytes);
    lq_ifaceq_init_headers(ifq);
}

static LiuqinIris2Status lq_ifaceq_indices(const LiuqinIris2IfaceQueues *ifq,
                                           LiuqinIris2QueueId qid,
                                           uint32_t *out_rbyte,
                                           uint32_t *out_wbyte,
                                           uint32_t *out_rbytes)
{
    if (!ifq || !ifq->initialized || (uint32_t)qid >= LIUQIN_IRIS2_Q_COUNT) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    const LiuqinIris2QueueInfo *qi = &ifq->q[qid];
    if (!qi->qhdr || !qi->ring_cpu || !lq_is_pow2_u32(qi->ring_bytes)) {
        return LIUQIN_IRIS2_ERR_QUEUE_CORRUPT;
    }
    const uint32_t q_words = qi->ring_bytes / 4u;
    if (qi->qhdr->q_size != q_words ||
        qi->qhdr->read_idx >= q_words ||
        qi->qhdr->write_idx >= q_words) {
        return LIUQIN_IRIS2_ERR_QUEUE_CORRUPT;
    }
    *out_rbyte  = qi->qhdr->read_idx * 4u;
    *out_wbyte  = qi->qhdr->write_idx * 4u;
    *out_rbytes = qi->ring_bytes;
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_ifaceq_used_bytes(const LiuqinIris2IfaceQueues *ifq,
                                                 LiuqinIris2QueueId qid,
                                                 uint32_t *out_used)
{
    if (!out_used) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    uint32_t r = 0u, w = 0u, sz = 0u;
    const LiuqinIris2Status st = lq_ifaceq_indices(ifq, qid, &r, &w, &sz);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    *out_used = (w >= r) ? (w - r) : (sz - (r - w));
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_ifaceq_free_bytes(const LiuqinIris2IfaceQueues *ifq,
                                                 LiuqinIris2QueueId qid,
                                                 uint32_t *out_free)
{
    if (!out_free) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    uint32_t used = 0u;
    const LiuqinIris2Status st = liuqin_iris2_ifaceq_used_bytes(ifq, qid, &used);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    const uint32_t sz = ifq->q[qid].ring_bytes;
    /* Reserve 4-byte sentinel word so full never aliases empty (write_idx == read_idx) */
    *out_free = (sz > used + 4u) ? (sz - used - 4u) : 0u;
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_ifaceq_write(LiuqinIris2IfaceQueues *ifq,
                                            LiuqinIris2QueueId qid,
                                            const uint8_t *pkt,
                                            uint32_t pkt_bytes)
{
    if (!ifq || !pkt) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    if (pkt_bytes < 8u || pkt_bytes > LIUQIN_IRIS2_MAX_PKT_SIZE || (pkt_bytes & 3u) != 0u) {
        return LIUQIN_IRIS2_ERR_BAD_PACKET;
    }
    /* First dword of every HFI packet is its byte size */
    if (lq_get_le32(pkt) != pkt_bytes) {
        return LIUQIN_IRIS2_ERR_BAD_PACKET;
    }

    uint32_t r = 0u, w = 0u, sz = 0u;
    const LiuqinIris2Status st = lq_ifaceq_indices(ifq, qid, &r, &w, &sz);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }

    const uint32_t used = (w >= r) ? (w - r) : (sz - (r - w));
    const uint32_t free_bytes = (sz > used + 4u) ? (sz - used - 4u) : 0u;
    if (pkt_bytes > free_bytes) {
        ifq->q[qid].qhdr->tx_req = 1u;
        return LIUQIN_IRIS2_ERR_QUEUE_FULL;
    }

    LiuqinIris2QueueInfo *qi = &ifq->q[qid];
    qi->qhdr->tx_req = 0u;

    const uint32_t tail = sz - w;
    uint32_t new_w = 0u;
    if (pkt_bytes < tail) {
        lq_memcpy(qi->ring_cpu + w, pkt, pkt_bytes);
        new_w = w + pkt_bytes;
    } else if (pkt_bytes == tail) {
        lq_memcpy(qi->ring_cpu + w, pkt, pkt_bytes);
        new_w = 0u;
        qi->wrap_count++;
    } else {
        const uint32_t rem = pkt_bytes - tail;
        lq_memcpy(qi->ring_cpu + w, pkt, tail);
        lq_memcpy(qi->ring_cpu, pkt + tail, rem);
        new_w = rem;
        qi->wrap_count++;
    }

    __atomic_thread_fence(__ATOMIC_RELEASE);
    qi->qhdr->write_idx = new_w / 4u;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    qi->packets_written++;
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_ifaceq_read(LiuqinIris2IfaceQueues *ifq,
                                           LiuqinIris2QueueId qid,
                                           uint8_t *out_pkt,
                                           uint32_t out_cap,
                                           uint32_t *out_bytes)
{
    if (!ifq || !out_pkt || !out_bytes || out_cap < 8u) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    *out_bytes = 0u;

    uint32_t r = 0u, w = 0u, sz = 0u;
    const LiuqinIris2Status st = lq_ifaceq_indices(ifq, qid, &r, &w, &sz);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }

    LiuqinIris2QueueInfo *qi = &ifq->q[qid];
    const uint32_t rx_req_val = (qid == LIUQIN_IRIS2_Q_MSG) ? 1u : 0u;

    if (r == w) {
        qi->qhdr->rx_req = rx_req_val;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        return LIUQIN_IRIS2_ERR_QUEUE_EMPTY;
    }

    __atomic_thread_fence(__ATOMIC_ACQUIRE);

    const uint32_t used = (w >= r) ? (w - r) : (sz - (r - w));
    const uint32_t pkt_size = lq_get_le32(qi->ring_cpu + r);
    if (pkt_size < 8u || pkt_size > LIUQIN_IRIS2_MAX_PKT_SIZE ||
        (pkt_size & 3u) != 0u || pkt_size > used) {
        return LIUQIN_IRIS2_ERR_BAD_PACKET;
    }
    if (pkt_size > out_cap) {
        return LIUQIN_IRIS2_ERR_BOUNDS;
    }

    const uint32_t tail = sz - r;
    uint32_t new_r = 0u;
    if (pkt_size < tail) {
        lq_memcpy(out_pkt, qi->ring_cpu + r, pkt_size);
        new_r = r + pkt_size;
    } else if (pkt_size == tail) {
        lq_memcpy(out_pkt, qi->ring_cpu + r, pkt_size);
        new_r = 0u;
        qi->wrap_count++;
    } else {
        const uint32_t rem = pkt_size - tail;
        lq_memcpy(out_pkt, qi->ring_cpu + r, tail);
        lq_memcpy(out_pkt + tail, qi->ring_cpu, rem);
        new_r = rem;
        qi->wrap_count++;
    }

    qi->qhdr->rx_req = rx_req_val;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    qi->qhdr->read_idx = new_r / 4u;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    qi->packets_read++;
    *out_bytes = pkt_size;
    return LIUQIN_IRIS2_OK;
}

/* =========================================================================
 * HFI v6 Packet Encoder & Decoder
 * ========================================================================= */

uint32_t liuqin_iris2_codec_to_hfi(LiuqinIris2Codec codec)
{
    switch (codec) {
    case LIUQIN_IRIS2_CODEC_H264:       return LIUQIN_HFI_VIDEO_CODEC_H264;
    case LIUQIN_IRIS2_CODEC_HEVC:       return LIUQIN_HFI_VIDEO_CODEC_HEVC;
    case LIUQIN_IRIS2_CODEC_HEVC_10BIT: return LIUQIN_HFI_VIDEO_CODEC_HEVC;
    case LIUQIN_IRIS2_CODEC_VP9:        return LIUQIN_HFI_VIDEO_CODEC_VP9;
    default:                            return 0u;
    }
}

uint32_t liuqin_iris2_pixfmt_to_hfi(LiuqinIris2PixelFormat fmt)
{
    switch (fmt) {
    case LIUQIN_IRIS2_PIXFMT_NV12:      return LIUQIN_HFI_COLOR_FMT_NV12;
    case LIUQIN_IRIS2_PIXFMT_NV12_UBWC: return LIUQIN_HFI_COLOR_FMT_NV12_UBWC;
    case LIUQIN_IRIS2_PIXFMT_P010:      return LIUQIN_HFI_COLOR_FMT_P010;
    case LIUQIN_IRIS2_PIXFMT_TP10_UBWC: return LIUQIN_HFI_COLOR_FMT_TP10_UBWC;
    default:                            return 0u;
    }
}

static uint32_t lq_domain_to_hfi(LiuqinIris2Domain domain)
{
    switch (domain) {
    case LIUQIN_IRIS2_DOMAIN_DECODE: return LIUQIN_HFI_SESSION_TYPE_DEC;
    case LIUQIN_IRIS2_DOMAIN_ENCODE: return LIUQIN_HFI_SESSION_TYPE_ENC;
    default:                         return 0u;
    }
}

LiuqinIris2Status liuqin_iris2_hfi_encode_sys_init(uint32_t arch_type,
                                                   uint8_t *out, size_t cap,
                                                   uint32_t *out_len)
{
    if (!out || !out_len || arch_type == 0u) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    if (cap < 12u) {
        return LIUQIN_IRIS2_ERR_BOUNDS;
    }
    lq_put_le32(out + 0u, 12u);
    lq_put_le32(out + 4u, LIUQIN_HFI_CMD_SYS_INIT);
    lq_put_le32(out + 8u, arch_type);
    *out_len = 12u;
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_hfi_encode_sys_image_version_req(uint8_t *out, size_t cap,
                                                                uint32_t *out_len)
{
    if (!out || !out_len) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    if (cap < 16u) {
        return LIUQIN_IRIS2_ERR_BOUNDS;
    }
    lq_put_le32(out + 0u,  16u);
    lq_put_le32(out + 4u,  LIUQIN_HFI_CMD_SYS_GET_PROPERTY);
    lq_put_le32(out + 8u,  1u);
    lq_put_le32(out + 12u, LIUQIN_HFI_PROP_SYS_IMAGE_VERSION);
    *out_len = 16u;
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_hfi_encode_sys_pc_prep(uint8_t *out, size_t cap,
                                                      uint32_t *out_len)
{
    if (!out || !out_len) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    if (cap < 8u) {
        return LIUQIN_IRIS2_ERR_BOUNDS;
    }
    lq_put_le32(out + 0u, 8u);
    lq_put_le32(out + 4u, LIUQIN_HFI_CMD_SYS_PC_PREP);
    *out_len = 8u;
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_hfi_encode_session_init(uint32_t session_id,
                                                       LiuqinIris2Domain domain,
                                                       LiuqinIris2Codec codec,
                                                       uint8_t *out, size_t cap,
                                                       uint32_t *out_len)
{
    if (!out || !out_len || session_id == 0u) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    const uint32_t hfi_dom = lq_domain_to_hfi(domain);
    const uint32_t hfi_cod = liuqin_iris2_codec_to_hfi(codec);
    if (hfi_dom == 0u || hfi_cod == 0u) {
        return LIUQIN_IRIS2_ERR_UNSUPPORTED;
    }
    if (domain == LIUQIN_IRIS2_DOMAIN_ENCODE && codec == LIUQIN_IRIS2_CODEC_VP9) {
        return LIUQIN_IRIS2_ERR_UNSUPPORTED;
    }
    if (cap < 20u) {
        return LIUQIN_IRIS2_ERR_BOUNDS;
    }
    lq_put_le32(out + 0u,  20u);
    lq_put_le32(out + 4u,  LIUQIN_HFI_CMD_SYS_SESSION_INIT);
    lq_put_le32(out + 8u,  session_id);
    lq_put_le32(out + 12u, hfi_dom);
    lq_put_le32(out + 16u, hfi_cod);
    *out_len = 20u;
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_hfi_encode_session_cmd(uint32_t pkt_type,
                                                      uint32_t session_id,
                                                      uint8_t *out, size_t cap,
                                                      uint32_t *out_len)
{
    if (!out || !out_len || session_id == 0u) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    switch (pkt_type) {
    case LIUQIN_HFI_CMD_SYS_SESSION_END:
    case LIUQIN_HFI_CMD_SESSION_LOAD_RESOURCES:
    case LIUQIN_HFI_CMD_SESSION_START:
    case LIUQIN_HFI_CMD_SESSION_STOP:
    case LIUQIN_HFI_CMD_SESSION_RELEASE_RESOURCES:
    case LIUQIN_HFI_CMD_SESSION_CONTINUE:
        break;
    default:
        return LIUQIN_IRIS2_ERR_BAD_PACKET;
    }
    if (cap < 12u) {
        return LIUQIN_IRIS2_ERR_BOUNDS;
    }
    lq_put_le32(out + 0u, 12u);
    lq_put_le32(out + 4u, pkt_type);
    lq_put_le32(out + 8u, session_id);
    *out_len = 12u;
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_hfi_encode_session_set_property(uint32_t session_id,
                                                               uint32_t property_id,
                                                               const uint32_t *words,
                                                               uint32_t word_count,
                                                               uint8_t *out, size_t cap,
                                                               uint32_t *out_len)
{
    if (!out || !out_len || !words || session_id == 0u || property_id == 0u ||
        word_count == 0u || word_count > 8u) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    const uint32_t total = 20u + (word_count * 4u);
    if (cap < total) {
        return LIUQIN_IRIS2_ERR_BOUNDS;
    }
    lq_put_le32(out + 0u,  total);
    lq_put_le32(out + 4u,  LIUQIN_HFI_CMD_SESSION_SET_PROPERTY);
    lq_put_le32(out + 8u,  session_id);
    lq_put_le32(out + 12u, 1u); /* num_properties */
    lq_put_le32(out + 16u, property_id);
    for (uint32_t i = 0u; i < word_count; ++i) {
        lq_put_le32(out + 20u + (i * 4u), words[i]);
    }
    *out_len = total;
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_hfi_encode_session_flush(uint32_t session_id,
                                                        uint32_t flush_type,
                                                        uint8_t *out, size_t cap,
                                                        uint32_t *out_len)
{
    if (!out || !out_len || session_id == 0u) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    if (flush_type != LIUQIN_HFI_FLUSH_INPUT &&
        flush_type != LIUQIN_HFI_FLUSH_OUTPUT &&
        flush_type != LIUQIN_HFI_FLUSH_OUTPUT2 &&
        flush_type != LIUQIN_HFI_FLUSH_ALL) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    if (cap < 16u) {
        return LIUQIN_IRIS2_ERR_BOUNDS;
    }
    lq_put_le32(out + 0u,  16u);
    lq_put_le32(out + 4u,  LIUQIN_HFI_CMD_SESSION_FLUSH);
    lq_put_le32(out + 8u,  session_id);
    lq_put_le32(out + 12u, flush_type);
    *out_len = 16u;
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_hfi_encode_empty_buffer(const LiuqinIris2BufferCmd *cmd,
                                                       uint8_t *out, size_t cap,
                                                       uint32_t *out_len)
{
    if (!cmd || !out || !out_len || cmd->session_id == 0u) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    if (cmd->iova == 0ULL || (cmd->iova & LIUQIN_IRIS2_SMMU_PAGE_MASK) != 0ULL ||
        cmd->iova >= LIUQIN_IRIS2_IOVA_LIMIT) {
        return LIUQIN_IRIS2_ERR_UNALIGNED;
    }
    if (cmd->alloc_len == 0u || cmd->offset > cmd->alloc_len ||
        cmd->filled_len > (cmd->alloc_len - cmd->offset)) {
        return LIUQIN_IRIS2_ERR_BOUNDS;
    }

    const uint32_t ts_lo = (uint32_t)(cmd->timestamp_ns & 0xFFFFFFFFULL);
    const uint32_t ts_hi = (uint32_t)(cmd->timestamp_ns >> 32u);

    if (!cmd->uncompressed) {
        if (cap < 60u) {
            return LIUQIN_IRIS2_ERR_BOUNDS;
        }
        lq_put_le32(out + 0u,  60u);
        lq_put_le32(out + 4u,  LIUQIN_HFI_CMD_SESSION_EMPTY_BUFFER);
        lq_put_le32(out + 8u,  cmd->session_id);
        lq_put_le32(out + 12u, ts_hi);
        lq_put_le32(out + 16u, ts_lo);
        lq_put_le32(out + 20u, cmd->flags);
        lq_put_le32(out + 24u, 0u); /* mark_target */
        lq_put_le32(out + 28u, 0u); /* mark_data */
        lq_put_le32(out + 32u, cmd->offset);
        lq_put_le32(out + 36u, cmd->alloc_len);
        lq_put_le32(out + 40u, cmd->filled_len);
        lq_put_le32(out + 44u, cmd->tag);
        lq_put_le32(out + 48u, (uint32_t)cmd->iova);
        lq_put_le32(out + 52u, (uint32_t)cmd->extradata_iova);
        lq_put_le32(out + 56u, 0u);
        *out_len = 60u;
    } else {
        if (cap < 64u) {
            return LIUQIN_IRIS2_ERR_BOUNDS;
        }
        lq_put_le32(out + 0u,  64u);
        lq_put_le32(out + 4u,  LIUQIN_HFI_CMD_SESSION_EMPTY_BUFFER);
        lq_put_le32(out + 8u,  cmd->session_id);
        lq_put_le32(out + 12u, 0u); /* view_id */
        lq_put_le32(out + 16u, ts_hi);
        lq_put_le32(out + 20u, ts_lo);
        lq_put_le32(out + 24u, cmd->flags);
        lq_put_le32(out + 28u, 0u); /* mark_target */
        lq_put_le32(out + 32u, 0u); /* mark_data */
        lq_put_le32(out + 36u, cmd->alloc_len);
        lq_put_le32(out + 40u, cmd->filled_len);
        lq_put_le32(out + 44u, cmd->offset);
        lq_put_le32(out + 48u, cmd->tag);
        lq_put_le32(out + 52u, (uint32_t)cmd->iova);
        lq_put_le32(out + 56u, (uint32_t)cmd->extradata_iova);
        lq_put_le32(out + 60u, 0u);
        *out_len = 64u;
    }
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_hfi_encode_fill_buffer(const LiuqinIris2BufferCmd *cmd,
                                                      uint8_t *out, size_t cap,
                                                      uint32_t *out_len)
{
    if (!cmd || !out || !out_len || cmd->session_id == 0u) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    if (cmd->iova == 0ULL || (cmd->iova & LIUQIN_IRIS2_SMMU_PAGE_MASK) != 0ULL ||
        cmd->iova >= LIUQIN_IRIS2_IOVA_LIMIT) {
        return LIUQIN_IRIS2_ERR_UNALIGNED;
    }
    if (cmd->alloc_len == 0u || cmd->offset > cmd->alloc_len) {
        return LIUQIN_IRIS2_ERR_BOUNDS;
    }
    if (cap < 44u) {
        return LIUQIN_IRIS2_ERR_BOUNDS;
    }

    lq_put_le32(out + 0u,  44u);
    lq_put_le32(out + 4u,  LIUQIN_HFI_CMD_SESSION_FILL_BUFFER);
    lq_put_le32(out + 8u,  cmd->session_id);
    lq_put_le32(out + 12u, cmd->stream_id);
    lq_put_le32(out + 16u, cmd->offset);
    lq_put_le32(out + 20u, cmd->alloc_len);
    lq_put_le32(out + 24u, cmd->filled_len);
    lq_put_le32(out + 28u, cmd->tag);
    lq_put_le32(out + 32u, (uint32_t)cmd->iova);
    lq_put_le32(out + 36u, (uint32_t)cmd->extradata_iova);
    lq_put_le32(out + 40u, 0u);
    *out_len = 44u;
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_hfi_encode_msg_sys_init_done(uint32_t error_type,
                                                            uint8_t *out, size_t cap,
                                                            uint32_t *out_len)
{
    if (!out || !out_len) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    if (cap < 16u) {
        return LIUQIN_IRIS2_ERR_BOUNDS;
    }
    lq_put_le32(out + 0u,  16u);
    lq_put_le32(out + 4u,  LIUQIN_HFI_MSG_SYS_INIT);
    lq_put_le32(out + 8u,  error_type);
    lq_put_le32(out + 12u, 0u);
    *out_len = 16u;
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_hfi_encode_msg_image_version(const char *fw_version,
                                                            uint8_t *out, size_t cap,
                                                            uint32_t *out_len)
{
    if (!fw_version || !out || !out_len || fw_version[0] == '\0') {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    const uint32_t total = 16u + LIUQIN_IRIS2_FW_VERSION_LEN;
    if (cap < total) {
        return LIUQIN_IRIS2_ERR_BOUNDS;
    }
    lq_memzero(out, total);
    lq_put_le32(out + 0u,  total);
    lq_put_le32(out + 4u,  LIUQIN_HFI_MSG_SYS_PROPERTY_INFO);
    lq_put_le32(out + 8u,  1u);
    lq_put_le32(out + 12u, LIUQIN_HFI_PROP_SYS_IMAGE_VERSION);
    lq_strlcpy((char *)(out + 16u), fw_version, LIUQIN_IRIS2_FW_VERSION_LEN);
    *out_len = total;
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_hfi_encode_msg_sys_pc_prep_done(uint32_t error_type,
                                                               uint8_t *out, size_t cap,
                                                               uint32_t *out_len)
{
    if (!out || !out_len) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    if (cap < 12u) {
        return LIUQIN_IRIS2_ERR_BOUNDS;
    }
    lq_put_le32(out + 0u, 12u);
    lq_put_le32(out + 4u, LIUQIN_HFI_MSG_SYS_PC_PREP);
    lq_put_le32(out + 8u, error_type);
    *out_len = 12u;
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_hfi_encode_msg_session_done(uint32_t msg_type,
                                                           uint32_t session_id,
                                                           uint32_t error_type,
                                                           uint32_t extra_word,
                                                           bool has_extra_word,
                                                           uint8_t *out, size_t cap,
                                                           uint32_t *out_len)
{
    if (!out || !out_len || session_id == 0u) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    bool need_extra = false;
    switch (msg_type) {
    case LIUQIN_HFI_MSG_SYS_SESSION_INIT:
    case LIUQIN_HFI_MSG_SESSION_FLUSH:
        need_extra = true;
        break;
    case LIUQIN_HFI_MSG_SYS_SESSION_END:
    case LIUQIN_HFI_MSG_SESSION_LOAD_RESOURCES:
    case LIUQIN_HFI_MSG_SESSION_START:
    case LIUQIN_HFI_MSG_SESSION_STOP:
    case LIUQIN_HFI_MSG_SESSION_RELEASE_RESOURCES:
    case LIUQIN_HFI_MSG_SESSION_RELEASE_BUFFERS:
        need_extra = false;
        break;
    default:
        return LIUQIN_IRIS2_ERR_BAD_PACKET;
    }

    const uint32_t total = (need_extra || has_extra_word) ? 20u : 16u;
    if (cap < total) {
        return LIUQIN_IRIS2_ERR_BOUNDS;
    }
    lq_put_le32(out + 0u,  total);
    lq_put_le32(out + 4u,  msg_type);
    lq_put_le32(out + 8u,  session_id);
    lq_put_le32(out + 12u, error_type);
    if (total == 20u) {
        lq_put_le32(out + 16u, extra_word);
    }
    *out_len = total;
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_hfi_encode_msg_empty_buf_done(const LiuqinIris2BufferDone *done,
                                                             uint8_t *out, size_t cap,
                                                             uint32_t *out_len)
{
    if (!done || !out || !out_len || done->session_id == 0u) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    if (cap < 36u) {
        return LIUQIN_IRIS2_ERR_BOUNDS;
    }
    lq_put_le32(out + 0u,  36u);
    lq_put_le32(out + 4u,  LIUQIN_HFI_MSG_SESSION_EMPTY_BUFFER);
    lq_put_le32(out + 8u,  done->session_id);
    lq_put_le32(out + 12u, done->error_type);
    lq_put_le32(out + 16u, done->offset);
    lq_put_le32(out + 20u, done->filled_len);
    lq_put_le32(out + 24u, done->tag);
    lq_put_le32(out + 28u, (uint32_t)done->iova);
    lq_put_le32(out + 32u, (uint32_t)done->extradata_iova);
    *out_len = 36u;
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_hfi_encode_msg_fill_buf_done(const LiuqinIris2BufferDone *done,
                                                            uint8_t *out, size_t cap,
                                                            uint32_t *out_len)
{
    if (!done || !out || !out_len || done->session_id == 0u) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    const uint32_t ts_lo = (uint32_t)(done->timestamp_ns & 0xFFFFFFFFULL);
    const uint32_t ts_hi = (uint32_t)(done->timestamp_ns >> 32u);

    if (done->compressed) {
        if (cap < 72u) {
            return LIUQIN_IRIS2_ERR_BOUNDS;
        }
        lq_put_le32(out + 0u,  72u);
        lq_put_le32(out + 4u,  LIUQIN_HFI_MSG_SESSION_FILL_BUFFER);
        lq_put_le32(out + 8u,  done->session_id);
        lq_put_le32(out + 12u, ts_hi);
        lq_put_le32(out + 16u, ts_lo);
        lq_put_le32(out + 20u, done->error_type);
        lq_put_le32(out + 24u, done->flags);
        lq_put_le32(out + 28u, 0u); /* mark_target */
        lq_put_le32(out + 32u, 0u); /* mark_data */
        lq_put_le32(out + 36u, 0u); /* stats */
        lq_put_le32(out + 40u, done->offset);
        lq_put_le32(out + 44u, done->alloc_len);
        lq_put_le32(out + 48u, done->filled_len);
        lq_put_le32(out + 52u, 0u); /* input_tag */
        lq_put_le32(out + 56u, done->tag);
        lq_put_le32(out + 60u, done->picture_type);
        lq_put_le32(out + 64u, (uint32_t)done->iova);
        lq_put_le32(out + 68u, (uint32_t)done->extradata_iova);
        *out_len = 72u;
    } else {
        if (cap < 100u) {
            return LIUQIN_IRIS2_ERR_BOUNDS;
        }
        lq_put_le32(out + 0u,  100u);
        lq_put_le32(out + 4u,  LIUQIN_HFI_MSG_SESSION_FILL_BUFFER);
        lq_put_le32(out + 8u,  done->session_id);
        lq_put_le32(out + 12u, 0u); /* stream_id */
        lq_put_le32(out + 16u, 0u); /* view_id */
        lq_put_le32(out + 20u, done->error_type);
        lq_put_le32(out + 24u, ts_hi);
        lq_put_le32(out + 28u, ts_lo);
        lq_put_le32(out + 32u, done->flags);
        lq_put_le32(out + 36u, 0u); /* mark_target */
        lq_put_le32(out + 40u, 0u); /* mark_data */
        lq_put_le32(out + 44u, 0u); /* stats */
        lq_put_le32(out + 48u, done->alloc_len);
        lq_put_le32(out + 52u, done->filled_len);
        lq_put_le32(out + 56u, done->offset);
        lq_put_le32(out + 60u, done->frame_width);
        lq_put_le32(out + 64u, done->frame_height);
        lq_put_le32(out + 68u, 0u); /* start_x */
        lq_put_le32(out + 72u, 0u); /* start_y */
        lq_put_le32(out + 76u, 0u); /* input_tag */
        lq_put_le32(out + 80u, 0u); /* input_tag2 */
        lq_put_le32(out + 84u, done->tag);
        lq_put_le32(out + 88u, done->picture_type);
        lq_put_le32(out + 92u, (uint32_t)done->iova);
        lq_put_le32(out + 96u, (uint32_t)done->extradata_iova);
        *out_len = 100u;
    }
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_hfi_encode_msg_event_notify(const LiuqinIris2EventNotify *evt,
                                                           uint8_t *out, size_t cap,
                                                           uint32_t *out_len)
{
    if (!evt || !out || !out_len) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    if (cap < 24u) {
        return LIUQIN_IRIS2_ERR_BOUNDS;
    }

    uint32_t pos = 24u;
    uint32_t data1 = evt->event_data1;
    uint32_t data2 = evt->event_data2;

    if (evt->event_id == LIUQIN_HFI_EVENT_SESSION_SEQ_CHANGED) {
        if (evt->session_id == 0u) {
            return LIUQIN_IRIS2_ERR_INVALID_ARG;
        }
        data1 = evt->seq.sufficient_buffers
                    ? LIUQIN_HFI_EVENT_SEQ_CHANGED_SUFFICIENT
                    : LIUQIN_HFI_EVENT_SEQ_CHANGED_INSUFFICIENT;
        uint32_t nprops = 0u;

        if (evt->seq.has_frame_size) {
            if (pos + 16u > cap) {
                return LIUQIN_IRIS2_ERR_BOUNDS;
            }
            lq_put_le32(out + pos + 0u,  LIUQIN_HFI_PROP_PARAM_FRAME_SIZE);
            lq_put_le32(out + pos + 4u,  LIUQIN_HFI_BUFFER_OUTPUT);
            lq_put_le32(out + pos + 8u,  evt->seq.width);
            lq_put_le32(out + pos + 12u, evt->seq.height);
            pos += 16u;
            nprops++;
        }
        if (evt->seq.has_bit_depth) {
            if (pos + 12u > cap) {
                return LIUQIN_IRIS2_ERR_BOUNDS;
            }
            lq_put_le32(out + pos + 0u, LIUQIN_HFI_PROP_PARAM_VDEC_PIXEL_BITDEPTH);
            lq_put_le32(out + pos + 4u, LIUQIN_HFI_BUFFER_OUTPUT);
            lq_put_le32(out + pos + 8u, evt->seq.bit_depth);
            pos += 12u;
            nprops++;
        }
        if (evt->seq.has_dpb_count) {
            if (pos + 24u > cap) {
                return LIUQIN_IRIS2_ERR_BOUNDS;
            }
            lq_put_le32(out + pos + 0u,  LIUQIN_HFI_PROP_PARAM_VDEC_DPB_COUNTS);
            lq_put_le32(out + pos + 4u,  evt->seq.dpb_min_count); /* max_dpb_count */
            lq_put_le32(out + pos + 8u,  evt->seq.dpb_min_count); /* max_ref_frames */
            lq_put_le32(out + pos + 12u, evt->seq.dpb_min_count); /* max_dec_buffering */
            lq_put_le32(out + pos + 16u, 0u);                     /* max_reorder_frames */
            lq_put_le32(out + pos + 20u, evt->seq.dpb_min_count); /* fw_min_count */
            pos += 24u;
            nprops++;
        }
        if (evt->seq.has_crop) {
            if (pos + 32u > cap) {
                return LIUQIN_IRIS2_ERR_BOUNDS;
            }
            lq_put_le32(out + pos + 0u,  LIUQIN_HFI_INDEX_EXTRADATA_INPUT_CROP);
            lq_put_le32(out + pos + 4u,  28u); /* extradata struct size */
            lq_put_le32(out + pos + 8u,  1u);  /* version */
            lq_put_le32(out + pos + 12u, 1u);  /* port_index */
            lq_put_le32(out + pos + 16u, evt->seq.crop_left);
            lq_put_le32(out + pos + 20u, evt->seq.crop_top);
            lq_put_le32(out + pos + 24u, evt->seq.crop_width);
            lq_put_le32(out + pos + 28u, evt->seq.crop_height);
            pos += 32u;
            nprops++;
        }
        if (nprops == 0u) {
            return LIUQIN_IRIS2_ERR_INVALID_ARG;
        }
        data2 = nprops;
    } else if (evt->event_id != LIUQIN_HFI_EVENT_SYS_ERROR &&
               evt->event_id != LIUQIN_HFI_EVENT_SESSION_ERROR) {
        return LIUQIN_IRIS2_ERR_BAD_PACKET;
    }

    lq_put_le32(out + 0u,  pos);
    lq_put_le32(out + 4u,  LIUQIN_HFI_MSG_EVENT_NOTIFY);
    lq_put_le32(out + 8u,  evt->session_id);
    lq_put_le32(out + 12u, evt->event_id);
    lq_put_le32(out + 16u, data1);
    lq_put_le32(out + 20u, data2);
    *out_len = pos;
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_hfi_encode_msg_sys_debug(uint32_t msg_type,
                                                        uint64_t timestamp_ns,
                                                        const char *text,
                                                        uint8_t *out, size_t cap,
                                                        uint32_t *out_len)
{
    if (!text || !out || !out_len) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    const uint32_t raw_len = (uint32_t)lq_strnlen(text, 127u) + 1u;
    uint32_t aligned_len = 0u;
    if (!lq_align_up_u32(raw_len, 4u, &aligned_len)) {
        return LIUQIN_IRIS2_ERR_BOUNDS;
    }
    const uint32_t total = 24u + aligned_len;
    if (cap < total) {
        return LIUQIN_IRIS2_ERR_BOUNDS;
    }
    lq_memzero(out, total);
    lq_put_le32(out + 0u,  total);
    lq_put_le32(out + 4u,  LIUQIN_HFI_MSG_SYS_DEBUG);
    lq_put_le32(out + 8u,  msg_type);
    lq_put_le32(out + 12u, raw_len);
    lq_put_le32(out + 16u, (uint32_t)(timestamp_ns >> 32u));
    lq_put_le32(out + 20u, (uint32_t)(timestamp_ns & 0xFFFFFFFFULL));
    lq_memcpy(out + 24u, text, raw_len - 1u);
    out[24u + raw_len - 1u] = '\0';
    *out_len = total;
    return LIUQIN_IRIS2_OK;
}

static LiuqinIris2Status lq_decode_seq_changed_props(const uint8_t *buf,
                                                     size_t buf_len,
                                                     uint32_t num_props,
                                                     LiuqinIris2SeqChangeInfo *seq)
{
    if (num_props == 0u || num_props > LIUQIN_IRIS2_MAX_SEQ_PROPS) {
        return LIUQIN_IRIS2_ERR_BAD_PACKET;
    }
    size_t pos = 0u;
    for (uint32_t i = 0u; i < num_props; ++i) {
        if (pos + 4u > buf_len) {
            return LIUQIN_IRIS2_ERR_BAD_PACKET;
        }
        const uint32_t ptype = lq_get_le32(buf + pos);
        pos += 4u;
        switch (ptype) {
        case LIUQIN_HFI_PROP_PARAM_FRAME_SIZE:
            if (pos + 12u > buf_len) {
                return LIUQIN_IRIS2_ERR_BAD_PACKET;
            }
            seq->width          = lq_get_le32(buf + pos + 4u);
            seq->height         = lq_get_le32(buf + pos + 8u);
            seq->has_frame_size = true;
            pos += 12u;
            break;
        case LIUQIN_HFI_PROP_PARAM_VDEC_PIXEL_BITDEPTH:
            if (pos + 8u > buf_len) {
                return LIUQIN_IRIS2_ERR_BAD_PACKET;
            }
            seq->bit_depth     = lq_get_le32(buf + pos + 4u);
            seq->has_bit_depth = true;
            pos += 8u;
            break;
        case LIUQIN_HFI_PROP_PARAM_VDEC_DPB_COUNTS:
            if (pos + 20u > buf_len) {
                return LIUQIN_IRIS2_ERR_BAD_PACKET;
            }
            seq->dpb_min_count = lq_get_le32(buf + pos + 16u);
            seq->has_dpb_count = true;
            pos += 20u;
            break;
        case LIUQIN_HFI_PROP_PARAM_PROFILE_LEVEL:
            if (pos + 8u > buf_len) {
                return LIUQIN_IRIS2_ERR_BAD_PACKET;
            }
            seq->profile = lq_get_le32(buf + pos + 0u);
            seq->level   = lq_get_le32(buf + pos + 4u);
            pos += 8u;
            break;
        case LIUQIN_HFI_PROP_PARAM_VDEC_COLOUR_SPACE:
            if (pos + 4u > buf_len) {
                return LIUQIN_IRIS2_ERR_BAD_PACKET;
            }
            seq->colour_space = lq_get_le32(buf + pos);
            pos += 4u;
            break;
        case LIUQIN_HFI_INDEX_EXTRADATA_INPUT_CROP:
            if (pos + 28u > buf_len) {
                return LIUQIN_IRIS2_ERR_BAD_PACKET;
            }
            seq->crop_left   = lq_get_le32(buf + pos + 12u);
            seq->crop_top    = lq_get_le32(buf + pos + 16u);
            seq->crop_width  = lq_get_le32(buf + pos + 20u);
            seq->crop_height = lq_get_le32(buf + pos + 24u);
            seq->has_crop    = true;
            pos += 28u;
            break;
        default:
            return LIUQIN_IRIS2_ERR_BAD_PACKET;
        }
    }
    if (pos != buf_len) {
        return LIUQIN_IRIS2_ERR_BAD_PACKET;
    }
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_hfi_decode_packet(const uint8_t *pkt,
                                                 size_t pkt_len,
                                                 LiuqinIris2HfiDecodedPacket *out_dec)
{
    if (!pkt || !out_dec) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    if (pkt_len < 8u || pkt_len > LIUQIN_IRIS2_MAX_PKT_SIZE || (pkt_len & 3u) != 0u) {
        return LIUQIN_IRIS2_ERR_BAD_PACKET;
    }

    const uint32_t hdr_size = lq_get_le32(pkt + 0u);
    const uint32_t pkt_type = lq_get_le32(pkt + 4u);
    if ((size_t)hdr_size != pkt_len) {
        return LIUQIN_IRIS2_ERR_BAD_PACKET;
    }

    lq_memzero(out_dec, sizeof(*out_dec));
    out_dec->pkt_type = pkt_type;
    out_dec->pkt_size = hdr_size;

    switch (pkt_type) {
    case LIUQIN_HFI_CMD_SYS_INIT:
        if (pkt_len != 12u) {
            return LIUQIN_IRIS2_ERR_BAD_PACKET;
        }
        out_dec->u.sys_init.arch_type = lq_get_le32(pkt + 8u);
        return (out_dec->u.sys_init.arch_type != 0u) ? LIUQIN_IRIS2_OK
                                                     : LIUQIN_IRIS2_ERR_BAD_PACKET;

    case LIUQIN_HFI_CMD_SYS_PC_PREP:
        return (pkt_len == 8u) ? LIUQIN_IRIS2_OK : LIUQIN_IRIS2_ERR_BAD_PACKET;

    case LIUQIN_HFI_CMD_SYS_GET_PROPERTY:
        if (pkt_len != 16u || lq_get_le32(pkt + 8u) != 1u) {
            return LIUQIN_IRIS2_ERR_BAD_PACKET;
        }
        out_dec->u.sys_prop.property_id = lq_get_le32(pkt + 12u);
        return LIUQIN_IRIS2_OK;

    case LIUQIN_HFI_CMD_SYS_SESSION_INIT:
        if (pkt_len != 20u) {
            return LIUQIN_IRIS2_ERR_BAD_PACKET;
        }
        out_dec->session_id                    = lq_get_le32(pkt + 8u);
        out_dec->u.session_init.session_domain = lq_get_le32(pkt + 12u);
        out_dec->u.session_init.session_codec  = lq_get_le32(pkt + 16u);
        if (out_dec->session_id == 0u ||
            (out_dec->u.session_init.session_domain != LIUQIN_HFI_SESSION_TYPE_DEC &&
             out_dec->u.session_init.session_domain != LIUQIN_HFI_SESSION_TYPE_ENC)) {
            return LIUQIN_IRIS2_ERR_BAD_PACKET;
        }
        return LIUQIN_IRIS2_OK;

    case LIUQIN_HFI_CMD_SYS_SESSION_END:
    case LIUQIN_HFI_CMD_SESSION_LOAD_RESOURCES:
    case LIUQIN_HFI_CMD_SESSION_START:
    case LIUQIN_HFI_CMD_SESSION_STOP:
    case LIUQIN_HFI_CMD_SESSION_RELEASE_RESOURCES:
    case LIUQIN_HFI_CMD_SESSION_CONTINUE:
        if (pkt_len != 12u) {
            return LIUQIN_IRIS2_ERR_BAD_PACKET;
        }
        out_dec->session_id = lq_get_le32(pkt + 8u);
        return (out_dec->session_id != 0u) ? LIUQIN_IRIS2_OK : LIUQIN_IRIS2_ERR_BAD_PACKET;

    case LIUQIN_HFI_CMD_SESSION_SET_PROPERTY: {
        if (pkt_len < 24u || pkt_len > 52u) {
            return LIUQIN_IRIS2_ERR_BAD_PACKET;
        }
        out_dec->session_id = lq_get_le32(pkt + 8u);
        const uint32_t nprop = lq_get_le32(pkt + 12u);
        if (out_dec->session_id == 0u || nprop != 1u) {
            return LIUQIN_IRIS2_ERR_BAD_PACKET;
        }
        out_dec->u.session_prop.property_id = lq_get_le32(pkt + 16u);
        const uint32_t wc = (uint32_t)((pkt_len - 20u) / 4u);
        out_dec->u.session_prop.word_count = wc;
        for (uint32_t i = 0u; i < wc; ++i) {
            out_dec->u.session_prop.words[i] = lq_get_le32(pkt + 20u + (i * 4u));
        }
        return LIUQIN_IRIS2_OK;
    }

    case LIUQIN_HFI_CMD_SESSION_FLUSH:
        if (pkt_len != 16u) {
            return LIUQIN_IRIS2_ERR_BAD_PACKET;
        }
        out_dec->session_id        = lq_get_le32(pkt + 8u);
        out_dec->u.flush.flush_type = lq_get_le32(pkt + 12u);
        if (out_dec->session_id == 0u ||
            (out_dec->u.flush.flush_type != LIUQIN_HFI_FLUSH_INPUT &&
             out_dec->u.flush.flush_type != LIUQIN_HFI_FLUSH_OUTPUT &&
             out_dec->u.flush.flush_type != LIUQIN_HFI_FLUSH_OUTPUT2 &&
             out_dec->u.flush.flush_type != LIUQIN_HFI_FLUSH_ALL)) {
            return LIUQIN_IRIS2_ERR_BAD_PACKET;
        }
        return LIUQIN_IRIS2_OK;

    case LIUQIN_HFI_CMD_SESSION_EMPTY_BUFFER:
        if (pkt_len == 60u) {
            out_dec->session_id              = lq_get_le32(pkt + 8u);
            out_dec->u.buf_cmd.session_id    = out_dec->session_id;
            out_dec->u.buf_cmd.timestamp_ns  = ((uint64_t)lq_get_le32(pkt + 12u) << 32u) |
                                               (uint64_t)lq_get_le32(pkt + 16u);
            out_dec->u.buf_cmd.flags         = lq_get_le32(pkt + 20u);
            out_dec->u.buf_cmd.offset        = lq_get_le32(pkt + 32u);
            out_dec->u.buf_cmd.alloc_len     = lq_get_le32(pkt + 36u);
            out_dec->u.buf_cmd.filled_len    = lq_get_le32(pkt + 40u);
            out_dec->u.buf_cmd.tag           = lq_get_le32(pkt + 44u);
            out_dec->u.buf_cmd.iova          = (uint64_t)lq_get_le32(pkt + 48u);
            out_dec->u.buf_cmd.extradata_iova = (uint64_t)lq_get_le32(pkt + 52u);
            out_dec->u.buf_cmd.uncompressed  = false;
            return (out_dec->session_id != 0u) ? LIUQIN_IRIS2_OK : LIUQIN_IRIS2_ERR_BAD_PACKET;
        }
        if (pkt_len == 64u) {
            out_dec->session_id              = lq_get_le32(pkt + 8u);
            out_dec->u.buf_cmd.session_id    = out_dec->session_id;
            out_dec->u.buf_cmd.timestamp_ns  = ((uint64_t)lq_get_le32(pkt + 16u) << 32u) |
                                               (uint64_t)lq_get_le32(pkt + 20u);
            out_dec->u.buf_cmd.flags         = lq_get_le32(pkt + 24u);
            out_dec->u.buf_cmd.alloc_len     = lq_get_le32(pkt + 36u);
            out_dec->u.buf_cmd.filled_len    = lq_get_le32(pkt + 40u);
            out_dec->u.buf_cmd.offset        = lq_get_le32(pkt + 44u);
            out_dec->u.buf_cmd.tag           = lq_get_le32(pkt + 48u);
            out_dec->u.buf_cmd.iova          = (uint64_t)lq_get_le32(pkt + 52u);
            out_dec->u.buf_cmd.extradata_iova = (uint64_t)lq_get_le32(pkt + 56u);
            out_dec->u.buf_cmd.uncompressed  = true;
            return (out_dec->session_id != 0u) ? LIUQIN_IRIS2_OK : LIUQIN_IRIS2_ERR_BAD_PACKET;
        }
        return LIUQIN_IRIS2_ERR_BAD_PACKET;

    case LIUQIN_HFI_CMD_SESSION_FILL_BUFFER:
        if (pkt_len != 44u) {
            return LIUQIN_IRIS2_ERR_BAD_PACKET;
        }
        out_dec->session_id               = lq_get_le32(pkt + 8u);
        out_dec->u.buf_cmd.session_id     = out_dec->session_id;
        out_dec->u.buf_cmd.stream_id      = lq_get_le32(pkt + 12u);
        out_dec->u.buf_cmd.offset         = lq_get_le32(pkt + 16u);
        out_dec->u.buf_cmd.alloc_len      = lq_get_le32(pkt + 20u);
        out_dec->u.buf_cmd.filled_len     = lq_get_le32(pkt + 24u);
        out_dec->u.buf_cmd.tag            = lq_get_le32(pkt + 28u);
        out_dec->u.buf_cmd.iova           = (uint64_t)lq_get_le32(pkt + 32u);
        out_dec->u.buf_cmd.extradata_iova = (uint64_t)lq_get_le32(pkt + 36u);
        return (out_dec->session_id != 0u) ? LIUQIN_IRIS2_OK : LIUQIN_IRIS2_ERR_BAD_PACKET;

    case LIUQIN_HFI_MSG_SYS_INIT:
        if (pkt_len < 16u) {
            return LIUQIN_IRIS2_ERR_BAD_PACKET;
        }
        out_dec->error_type                = lq_get_le32(pkt + 8u);
        out_dec->u.sys_init.num_properties = lq_get_le32(pkt + 12u);
        return LIUQIN_IRIS2_OK;

    case LIUQIN_HFI_MSG_SYS_PC_PREP:
        if (pkt_len != 12u) {
            return LIUQIN_IRIS2_ERR_BAD_PACKET;
        }
        out_dec->error_type = lq_get_le32(pkt + 8u);
        return LIUQIN_IRIS2_OK;

    case LIUQIN_HFI_MSG_SYS_PROPERTY_INFO: {
        if (pkt_len < 20u) {
            return LIUQIN_IRIS2_ERR_BAD_PACKET;
        }
        const uint32_t nprop = lq_get_le32(pkt + 8u);
        const uint32_t prop  = lq_get_le32(pkt + 12u);
        if (nprop != 1u) {
            return LIUQIN_IRIS2_ERR_BAD_PACKET;
        }
        out_dec->u.sys_prop.property_id = prop;
        if (prop == LIUQIN_HFI_PROP_SYS_IMAGE_VERSION) {
            const size_t avail = pkt_len - 16u;
            if (avail < 4u || pkt[16u] == 0u) {
                return LIUQIN_IRIS2_ERR_BAD_PACKET;
            }
            const size_t copy_n = (avail < (LIUQIN_IRIS2_FW_VERSION_LEN - 1u))
                                      ? avail
                                      : (LIUQIN_IRIS2_FW_VERSION_LEN - 1u);
            for (size_t i = 0u; i < copy_n; ++i) {
                const uint8_t ch = pkt[16u + i];
                if (ch == 0u) {
                    out_dec->u.sys_prop.fw_version[i] = '\0';
                    break;
                }
                out_dec->u.sys_prop.fw_version[i] = (char)ch;
            }
            out_dec->u.sys_prop.fw_version[LIUQIN_IRIS2_FW_VERSION_LEN - 1u] = '\0';
        }
        return LIUQIN_IRIS2_OK;
    }

    case LIUQIN_HFI_MSG_SYS_SESSION_INIT:
        if (pkt_len < 20u) {
            return LIUQIN_IRIS2_ERR_BAD_PACKET;
        }
        out_dec->session_id                    = lq_get_le32(pkt + 8u);
        out_dec->error_type                    = lq_get_le32(pkt + 12u);
        out_dec->u.session_init.num_properties = lq_get_le32(pkt + 16u);
        return (out_dec->session_id != 0u) ? LIUQIN_IRIS2_OK : LIUQIN_IRIS2_ERR_BAD_PACKET;

    case LIUQIN_HFI_MSG_SYS_SESSION_END:
    case LIUQIN_HFI_MSG_SESSION_LOAD_RESOURCES:
    case LIUQIN_HFI_MSG_SESSION_START:
    case LIUQIN_HFI_MSG_SESSION_STOP:
    case LIUQIN_HFI_MSG_SESSION_RELEASE_RESOURCES:
    case LIUQIN_HFI_MSG_SESSION_RELEASE_BUFFERS:
        if (pkt_len != 16u) {
            return LIUQIN_IRIS2_ERR_BAD_PACKET;
        }
        out_dec->session_id = lq_get_le32(pkt + 8u);
        out_dec->error_type = lq_get_le32(pkt + 12u);
        return (out_dec->session_id != 0u) ? LIUQIN_IRIS2_OK : LIUQIN_IRIS2_ERR_BAD_PACKET;

    case LIUQIN_HFI_MSG_SESSION_FLUSH:
        if (pkt_len != 20u) {
            return LIUQIN_IRIS2_ERR_BAD_PACKET;
        }
        out_dec->session_id         = lq_get_le32(pkt + 8u);
        out_dec->error_type         = lq_get_le32(pkt + 12u);
        out_dec->u.flush.flush_type = lq_get_le32(pkt + 16u);
        return (out_dec->session_id != 0u) ? LIUQIN_IRIS2_OK : LIUQIN_IRIS2_ERR_BAD_PACKET;

    case LIUQIN_HFI_MSG_SESSION_EMPTY_BUFFER:
        if (pkt_len < 36u) {
            return LIUQIN_IRIS2_ERR_BAD_PACKET;
        }
        out_dec->session_id                = lq_get_le32(pkt + 8u);
        out_dec->error_type                = lq_get_le32(pkt + 12u);
        out_dec->u.buf_done.session_id     = out_dec->session_id;
        out_dec->u.buf_done.error_type     = out_dec->error_type;
        out_dec->u.buf_done.offset         = lq_get_le32(pkt + 16u);
        out_dec->u.buf_done.filled_len     = lq_get_le32(pkt + 20u);
        out_dec->u.buf_done.tag            = lq_get_le32(pkt + 24u);
        out_dec->u.buf_done.iova           = (uint64_t)lq_get_le32(pkt + 28u);
        out_dec->u.buf_done.extradata_iova = (uint64_t)lq_get_le32(pkt + 32u);
        return (out_dec->session_id != 0u) ? LIUQIN_IRIS2_OK : LIUQIN_IRIS2_ERR_BAD_PACKET;

    case LIUQIN_HFI_MSG_SESSION_FILL_BUFFER:
        if (pkt_len == 72u) {
            out_dec->session_id                = lq_get_le32(pkt + 8u);
            out_dec->error_type                = lq_get_le32(pkt + 20u);
            out_dec->u.buf_done.session_id     = out_dec->session_id;
            out_dec->u.buf_done.error_type     = out_dec->error_type;
            out_dec->u.buf_done.timestamp_ns   = ((uint64_t)lq_get_le32(pkt + 12u) << 32u) |
                                                 (uint64_t)lq_get_le32(pkt + 16u);
            out_dec->u.buf_done.flags          = lq_get_le32(pkt + 24u);
            out_dec->u.buf_done.offset         = lq_get_le32(pkt + 40u);
            out_dec->u.buf_done.alloc_len      = lq_get_le32(pkt + 44u);
            out_dec->u.buf_done.filled_len     = lq_get_le32(pkt + 48u);
            out_dec->u.buf_done.tag            = lq_get_le32(pkt + 56u);
            out_dec->u.buf_done.picture_type   = lq_get_le32(pkt + 60u);
            out_dec->u.buf_done.iova           = (uint64_t)lq_get_le32(pkt + 64u);
            out_dec->u.buf_done.extradata_iova = (uint64_t)lq_get_le32(pkt + 68u);
            out_dec->u.buf_done.compressed     = true;
            return (out_dec->session_id != 0u) ? LIUQIN_IRIS2_OK : LIUQIN_IRIS2_ERR_BAD_PACKET;
        }
        if (pkt_len == 100u) {
            out_dec->session_id                = lq_get_le32(pkt + 8u);
            out_dec->error_type                = lq_get_le32(pkt + 20u);
            out_dec->u.buf_done.session_id     = out_dec->session_id;
            out_dec->u.buf_done.error_type     = out_dec->error_type;
            out_dec->u.buf_done.timestamp_ns   = ((uint64_t)lq_get_le32(pkt + 24u) << 32u) |
                                                 (uint64_t)lq_get_le32(pkt + 28u);
            out_dec->u.buf_done.flags          = lq_get_le32(pkt + 32u);
            out_dec->u.buf_done.alloc_len      = lq_get_le32(pkt + 48u);
            out_dec->u.buf_done.filled_len     = lq_get_le32(pkt + 52u);
            out_dec->u.buf_done.offset         = lq_get_le32(pkt + 56u);
            out_dec->u.buf_done.frame_width    = lq_get_le32(pkt + 60u);
            out_dec->u.buf_done.frame_height   = lq_get_le32(pkt + 64u);
            out_dec->u.buf_done.tag            = lq_get_le32(pkt + 84u);
            out_dec->u.buf_done.picture_type   = lq_get_le32(pkt + 88u);
            out_dec->u.buf_done.iova           = (uint64_t)lq_get_le32(pkt + 92u);
            out_dec->u.buf_done.extradata_iova = (uint64_t)lq_get_le32(pkt + 96u);
            out_dec->u.buf_done.compressed     = false;
            return (out_dec->session_id != 0u) ? LIUQIN_IRIS2_OK : LIUQIN_IRIS2_ERR_BAD_PACKET;
        }
        return LIUQIN_IRIS2_ERR_BAD_PACKET;

    case LIUQIN_HFI_MSG_EVENT_NOTIFY: {
        if (pkt_len < 24u) {
            return LIUQIN_IRIS2_ERR_BAD_PACKET;
        }
        out_dec->session_id           = lq_get_le32(pkt + 8u);
        out_dec->u.event.session_id   = out_dec->session_id;
        out_dec->u.event.event_id     = lq_get_le32(pkt + 12u);
        out_dec->u.event.event_data1  = lq_get_le32(pkt + 16u);
        out_dec->u.event.event_data2  = lq_get_le32(pkt + 20u);

        if (out_dec->u.event.event_id == LIUQIN_HFI_EVENT_SYS_ERROR) {
            return (pkt_len == 24u) ? LIUQIN_IRIS2_OK : LIUQIN_IRIS2_ERR_BAD_PACKET;
        }
        if (out_dec->u.event.event_id == LIUQIN_HFI_EVENT_SESSION_ERROR) {
            return (out_dec->session_id != 0u && pkt_len == 24u)
                       ? LIUQIN_IRIS2_OK
                       : LIUQIN_IRIS2_ERR_BAD_PACKET;
        }
        if (out_dec->u.event.event_id == LIUQIN_HFI_EVENT_SESSION_SEQ_CHANGED) {
            if (out_dec->session_id == 0u) {
                return LIUQIN_IRIS2_ERR_BAD_PACKET;
            }
            if (out_dec->u.event.event_data1 == LIUQIN_HFI_EVENT_SEQ_CHANGED_SUFFICIENT) {
                out_dec->u.event.seq.sufficient_buffers = true;
            } else if (out_dec->u.event.event_data1 == LIUQIN_HFI_EVENT_SEQ_CHANGED_INSUFFICIENT) {
                out_dec->u.event.seq.sufficient_buffers = false;
            } else {
                return LIUQIN_IRIS2_ERR_BAD_PACKET;
            }
            return lq_decode_seq_changed_props(pkt + 24u, pkt_len - 24u,
                                               out_dec->u.event.event_data2,
                                               &out_dec->u.event.seq);
        }
        return LIUQIN_IRIS2_ERR_BAD_PACKET;
    }

    case LIUQIN_HFI_MSG_SYS_DEBUG: {
        if (pkt_len < 24u) {
            return LIUQIN_IRIS2_ERR_BAD_PACKET;
        }
        out_dec->u.dbg.msg_type     = lq_get_le32(pkt + 8u);
        out_dec->u.dbg.msg_size     = lq_get_le32(pkt + 12u);
        out_dec->u.dbg.timestamp_ns = ((uint64_t)lq_get_le32(pkt + 16u) << 32u) |
                                      (uint64_t)lq_get_le32(pkt + 20u);
        const size_t avail = pkt_len - 24u;
        if (out_dec->u.dbg.msg_size > avail) {
            return LIUQIN_IRIS2_ERR_BAD_PACKET;
        }
        const size_t n = (out_dec->u.dbg.msg_size < 127u) ? out_dec->u.dbg.msg_size : 127u;
        for (size_t i = 0u; i < n; ++i) {
            const uint8_t ch = pkt[24u + i];
            out_dec->u.dbg.text[i] = (char)ch;
            if (ch == 0u) {
                break;
            }
        }
        out_dec->u.dbg.text[127] = '\0';
        return LIUQIN_IRIS2_OK;
    }

    default:
        return LIUQIN_IRIS2_ERR_BAD_PACKET;
    }
}

/* =========================================================================
 * Video Surface & UBWC 4.0 Plane Layout + Hardware Capability Validator
 * ========================================================================= */

uint32_t liuqin_iris2_select_opp_hz(uint64_t required_hz)
{
    if (required_hz <= (uint64_t)LIUQIN_IRIS2_OPP_HZ_SVS) {
        return LIUQIN_IRIS2_OPP_HZ_SVS;
    }
    if (required_hz <= (uint64_t)LIUQIN_IRIS2_OPP_HZ_SVS_MED) {
        return LIUQIN_IRIS2_OPP_HZ_SVS_MED;
    }
    if (required_hz <= (uint64_t)LIUQIN_IRIS2_OPP_HZ_SVS_L1) {
        return LIUQIN_IRIS2_OPP_HZ_SVS_L1;
    }
    return LIUQIN_IRIS2_OPP_HZ_NOM;
}

LiuqinIris2Status liuqin_iris2_calc_surface_layout(uint32_t width,
                                                   uint32_t height,
                                                   LiuqinIris2PixelFormat fmt,
                                                   LiuqinIris2SurfaceLayout *out_layout)
{
    if (!out_layout) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    if (width < LIUQIN_IRIS2_DEC_MIN_W || height < LIUQIN_IRIS2_DEC_MIN_H ||
        width > LIUQIN_IRIS2_DEC_MAX_W || height > LIUQIN_IRIS2_DEC_MAX_H) {
        return LIUQIN_IRIS2_ERR_BOUNDS;
    }
    /* 4:2:0 subsampling requires even dimensions */
    if ((width & 1u) != 0u || (height & 1u) != 0u) {
        return LIUQIN_IRIS2_ERR_UNALIGNED;
    }

    LiuqinIris2SurfaceLayout lay;
    lq_memzero(&lay, sizeof(lay));
    lay.format           = fmt;
    lay.hfi_color_format = liuqin_iris2_pixfmt_to_hfi(fmt);
    lay.width            = width;
    lay.height           = height;

    const uint32_t chroma_w = width / 2u;
    const uint32_t chroma_h = height / 2u;

    switch (fmt) {
    case LIUQIN_IRIS2_PIXFMT_NV12: {
        lay.bit_depth = 8u;
        lay.is_ubwc   = false;
        if (!lq_align_up_u32(width, LIUQIN_IRIS2_NV12_STRIDE_ALIGN, &lay.y_stride_bytes) ||
            !lq_align_up_u32(height, LIUQIN_IRIS2_NV12_Y_SCANLINE_ALIGN, &lay.y_scanlines) ||
            !lq_align_up_u32(width, LIUQIN_IRIS2_NV12_STRIDE_ALIGN, &lay.uv_stride_bytes) ||
            !lq_align_up_u32(chroma_h, LIUQIN_IRIS2_NV12_UV_SCANLINE_ALIGN, &lay.uv_scanlines)) {
            return LIUQIN_IRIS2_ERR_BOUNDS;
        }
        const uint64_t y_raw  = (uint64_t)lay.y_stride_bytes * (uint64_t)lay.y_scanlines;
        const uint64_t uv_raw = (uint64_t)lay.uv_stride_bytes * (uint64_t)lay.uv_scanlines;
        if (!lq_align_up_u64(y_raw, LIUQIN_IRIS2_PLANE_ALIGN, &lay.y_plane_size) ||
            !lq_align_up_u64(uv_raw, LIUQIN_IRIS2_PLANE_ALIGN, &lay.uv_plane_size)) {
            return LIUQIN_IRIS2_ERR_BOUNDS;
        }
        lay.y_plane_offset  = 0ULL;
        lay.uv_plane_offset = lay.y_plane_size;
        lay.total_size      = lay.y_plane_size + lay.uv_plane_size;
        break;
    }

    case LIUQIN_IRIS2_PIXFMT_NV12_UBWC: {
        lay.bit_depth        = 8u;
        lay.is_ubwc          = true;
        lay.y_tile_w         = LIUQIN_IRIS2_NV12_UBWC_Y_TILE_W;  /* 32 */
        lay.y_tile_h         = LIUQIN_IRIS2_NV12_UBWC_Y_TILE_H;  /* 8 */
        lay.uv_tile_w        = LIUQIN_IRIS2_NV12_UBWC_UV_TILE_W; /* 16 UV pairs */
        lay.uv_tile_h        = LIUQIN_IRIS2_NV12_UBWC_UV_TILE_H; /* 8 */
        lay.ubwc_version     = LIUQIN_IRIS2_UBWC_VERSION;
        lay.highest_bank_bit = LIUQIN_IRIS2_UBWC_HIGHEST_BANK_BIT;
        lay.ubwc_swizzle     = LIUQIN_IRIS2_UBWC_SWIZZLE;
        lay.macrotile_mode   = LIUQIN_IRIS2_UBWC_MACROTILE_MODE;

        if (!lq_align_up_u32(lq_div_ceil_u32(width, lay.y_tile_w),
                             LIUQIN_IRIS2_UBWC_META_PITCH_ALIGN, &lay.y_meta_stride) ||
            !lq_align_up_u32(lq_div_ceil_u32(height, lay.y_tile_h),
                             LIUQIN_IRIS2_UBWC_META_H_ALIGN, &lay.y_meta_scanlines) ||
            !lq_align_up_u32(width, LIUQIN_IRIS2_NV12_STRIDE_ALIGN, &lay.y_stride_bytes) ||
            !lq_align_up_u32(height, LIUQIN_IRIS2_NV12_Y_SCANLINE_ALIGN, &lay.y_scanlines) ||
            !lq_align_up_u32(lq_div_ceil_u32(chroma_w, lay.uv_tile_w),
                             LIUQIN_IRIS2_UBWC_META_PITCH_ALIGN, &lay.uv_meta_stride) ||
            !lq_align_up_u32(lq_div_ceil_u32(chroma_h, lay.uv_tile_h),
                             LIUQIN_IRIS2_UBWC_META_H_ALIGN, &lay.uv_meta_scanlines) ||
            !lq_align_up_u32(width, LIUQIN_IRIS2_NV12_STRIDE_ALIGN, &lay.uv_stride_bytes) ||
            !lq_align_up_u32(chroma_h, LIUQIN_IRIS2_QC08C_UV_SCANLINE_ALIGN, &lay.uv_scanlines)) {
            return LIUQIN_IRIS2_ERR_BOUNDS;
        }

        const uint64_t ym_raw = (uint64_t)lay.y_meta_stride * (uint64_t)lay.y_meta_scanlines;
        const uint64_t y_raw  = (uint64_t)lay.y_stride_bytes * (uint64_t)lay.y_scanlines;
        const uint64_t cm_raw = (uint64_t)lay.uv_meta_stride * (uint64_t)lay.uv_meta_scanlines;
        const uint64_t c_raw  = (uint64_t)lay.uv_stride_bytes * (uint64_t)lay.uv_scanlines;
        if (!lq_align_up_u64(ym_raw, LIUQIN_IRIS2_PLANE_ALIGN, &lay.y_meta_size) ||
            !lq_align_up_u64(y_raw,  LIUQIN_IRIS2_PLANE_ALIGN, &lay.y_plane_size) ||
            !lq_align_up_u64(cm_raw, LIUQIN_IRIS2_PLANE_ALIGN, &lay.uv_meta_size) ||
            !lq_align_up_u64(c_raw,  LIUQIN_IRIS2_PLANE_ALIGN, &lay.uv_plane_size)) {
            return LIUQIN_IRIS2_ERR_BOUNDS;
        }
        lay.y_meta_offset   = 0ULL;
        lay.y_plane_offset  = lay.y_meta_size;
        lay.uv_meta_offset  = lay.y_plane_offset + lay.y_plane_size;
        lay.uv_plane_offset = lay.uv_meta_offset + lay.uv_meta_size;
        lay.total_size      = lay.uv_plane_offset + lay.uv_plane_size;
        break;
    }

    case LIUQIN_IRIS2_PIXFMT_P010: {
        lay.bit_depth = 10u;
        lay.is_ubwc   = false;
        if (width > UINT32_MAX / 2u) {
            return LIUQIN_IRIS2_ERR_BOUNDS;
        }
        const uint32_t row_bytes = width * 2u; /* 16-bit container per Y sample / 32-bit per UV pair */
        if (!lq_align_up_u32(row_bytes, LIUQIN_IRIS2_P010_STRIDE_ALIGN, &lay.y_stride_bytes) ||
            !lq_align_up_u32(height, LIUQIN_IRIS2_NV12_Y_SCANLINE_ALIGN, &lay.y_scanlines) ||
            !lq_align_up_u32(row_bytes, LIUQIN_IRIS2_P010_STRIDE_ALIGN, &lay.uv_stride_bytes) ||
            !lq_align_up_u32(chroma_h, LIUQIN_IRIS2_NV12_UV_SCANLINE_ALIGN, &lay.uv_scanlines)) {
            return LIUQIN_IRIS2_ERR_BOUNDS;
        }
        const uint64_t y_raw  = (uint64_t)lay.y_stride_bytes * (uint64_t)lay.y_scanlines;
        const uint64_t uv_raw = (uint64_t)lay.uv_stride_bytes * (uint64_t)lay.uv_scanlines;
        if (!lq_align_up_u64(y_raw, LIUQIN_IRIS2_PLANE_ALIGN, &lay.y_plane_size) ||
            !lq_align_up_u64(uv_raw, LIUQIN_IRIS2_PLANE_ALIGN, &lay.uv_plane_size)) {
            return LIUQIN_IRIS2_ERR_BOUNDS;
        }
        lay.y_plane_offset  = 0ULL;
        lay.uv_plane_offset = lay.y_plane_size;
        lay.total_size      = lay.y_plane_size + lay.uv_plane_size;
        break;
    }

    case LIUQIN_IRIS2_PIXFMT_TP10_UBWC: {
        lay.bit_depth        = 10u;
        lay.is_ubwc          = true;
        lay.y_tile_w         = LIUQIN_IRIS2_TP10_UBWC_Y_TILE_W;  /* 48 px = 64 B */
        lay.y_tile_h         = LIUQIN_IRIS2_TP10_UBWC_Y_TILE_H;  /* 4 rows */
        lay.uv_tile_w        = LIUQIN_IRIS2_TP10_UBWC_UV_TILE_W; /* 24 UV pairs = 64 B */
        lay.uv_tile_h        = LIUQIN_IRIS2_TP10_UBWC_UV_TILE_H; /* 4 rows */
        lay.ubwc_version     = LIUQIN_IRIS2_UBWC_VERSION;
        lay.highest_bank_bit = LIUQIN_IRIS2_UBWC_HIGHEST_BANK_BIT;
        lay.ubwc_swizzle     = LIUQIN_IRIS2_UBWC_SWIZZLE;
        lay.macrotile_mode   = LIUQIN_IRIS2_UBWC_MACROTILE_MODE;

        uint32_t aligned_pels = 0u;
        if (!lq_align_up_mult_u32(width, LIUQIN_IRIS2_TP10_LAL_TILE10, &aligned_pels)) {
            return LIUQIN_IRIS2_ERR_BOUNDS;
        }
        /* 3 x 10-bit pixels packed into 4 bytes => (aligned_pels / 3) * 4, aligned to 256 B */
        const uint32_t tp10_bytes = (aligned_pels / 3u) * 4u;
        if (!lq_align_up_u32(tp10_bytes, LIUQIN_IRIS2_TP10_STRIDE_ALIGN, &lay.y_stride_bytes) ||
            !lq_align_up_u32(height, LIUQIN_IRIS2_NV12_Y_SCANLINE_ALIGN, &lay.y_scanlines) ||
            !lq_align_up_u32(tp10_bytes, LIUQIN_IRIS2_TP10_STRIDE_ALIGN, &lay.uv_stride_bytes) ||
            !lq_align_up_u32(chroma_h, LIUQIN_IRIS2_QC08C_UV_SCANLINE_ALIGN, &lay.uv_scanlines) ||
            !lq_align_up_u32(lq_div_ceil_u32(width, lay.y_tile_w),
                             LIUQIN_IRIS2_UBWC_META_PITCH_ALIGN, &lay.y_meta_stride) ||
            !lq_align_up_u32(lq_div_ceil_u32(height, lay.y_tile_h),
                             LIUQIN_IRIS2_UBWC_META_H_ALIGN, &lay.y_meta_scanlines) ||
            !lq_align_up_u32(lq_div_ceil_u32(chroma_w, lay.uv_tile_w),
                             LIUQIN_IRIS2_UBWC_META_PITCH_ALIGN, &lay.uv_meta_stride) ||
            !lq_align_up_u32(lq_div_ceil_u32(chroma_h, lay.uv_tile_h),
                             LIUQIN_IRIS2_UBWC_META_H_ALIGN, &lay.uv_meta_scanlines)) {
            return LIUQIN_IRIS2_ERR_BOUNDS;
        }

        const uint64_t ym_raw = (uint64_t)lay.y_meta_stride * (uint64_t)lay.y_meta_scanlines;
        const uint64_t y_raw  = (uint64_t)lay.y_stride_bytes * (uint64_t)lay.y_scanlines;
        const uint64_t cm_raw = (uint64_t)lay.uv_meta_stride * (uint64_t)lay.uv_meta_scanlines;
        const uint64_t c_raw  = (uint64_t)lay.uv_stride_bytes * (uint64_t)lay.uv_scanlines;
        if (!lq_align_up_u64(ym_raw, LIUQIN_IRIS2_PLANE_ALIGN, &lay.y_meta_size) ||
            !lq_align_up_u64(y_raw,  LIUQIN_IRIS2_PLANE_ALIGN, &lay.y_plane_size) ||
            !lq_align_up_u64(cm_raw, LIUQIN_IRIS2_PLANE_ALIGN, &lay.uv_meta_size) ||
            !lq_align_up_u64(c_raw,  LIUQIN_IRIS2_PLANE_ALIGN, &lay.uv_plane_size)) {
            return LIUQIN_IRIS2_ERR_BOUNDS;
        }
        lay.y_meta_offset   = 0ULL;
        lay.y_plane_offset  = lay.y_meta_size;
        lay.uv_meta_offset  = lay.y_plane_offset + lay.y_plane_size;
        lay.uv_plane_offset = lay.uv_meta_offset + lay.uv_meta_size;
        lay.total_size      = lay.uv_plane_offset + lay.uv_plane_size;
        break;
    }

    default:
        return LIUQIN_IRIS2_ERR_UNSUPPORTED;
    }

    *out_layout = lay;
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_validate_stream_caps(const LiuqinIris2StreamConfig *cfg,
                                                    LiuqinIris2CapCheckResult *out_res)
{
    if (!cfg || !out_res) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    lq_memzero(out_res, sizeof(*out_res));

    const uint32_t hfi_dom = lq_domain_to_hfi(cfg->domain);
    const uint32_t hfi_cod = liuqin_iris2_codec_to_hfi(cfg->codec);
    if (hfi_dom == 0u || hfi_cod == 0u) {
        return LIUQIN_IRIS2_ERR_UNSUPPORTED;
    }

    /* VP9 hardware encode is not supported on SM8475 Iris2 / VPU2 */
    if (cfg->domain == LIUQIN_IRIS2_DOMAIN_ENCODE && cfg->codec == LIUQIN_IRIS2_CODEC_VP9) {
        return LIUQIN_IRIS2_ERR_UNSUPPORTED;
    }

    /* Validate pixel format <-> codec bit-depth pairing */
    const bool is_10bit_fmt = (cfg->pixel_format == LIUQIN_IRIS2_PIXFMT_P010 ||
                               cfg->pixel_format == LIUQIN_IRIS2_PIXFMT_TP10_UBWC);
    const bool is_8bit_fmt  = (cfg->pixel_format == LIUQIN_IRIS2_PIXFMT_NV12 ||
                               cfg->pixel_format == LIUQIN_IRIS2_PIXFMT_NV12_UBWC);
    if (!is_8bit_fmt && !is_10bit_fmt) {
        return LIUQIN_IRIS2_ERR_UNSUPPORTED;
    }
    if (cfg->codec == LIUQIN_IRIS2_CODEC_H264 && is_10bit_fmt) {
        return LIUQIN_IRIS2_ERR_UNSUPPORTED;
    }
    if (cfg->codec == LIUQIN_IRIS2_CODEC_HEVC_10BIT && !is_10bit_fmt) {
        return LIUQIN_IRIS2_ERR_UNSUPPORTED;
    }
    if (cfg->codec == LIUQIN_IRIS2_CODEC_HEVC && is_10bit_fmt) {
        return LIUQIN_IRIS2_ERR_UNSUPPORTED;
    }

    if (cfg->fps == 0u) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    if ((cfg->width & 1u) != 0u || (cfg->height & 1u) != 0u) {
        return LIUQIN_IRIS2_ERR_UNALIGNED;
    }

    const bool is_enc = (cfg->domain == LIUQIN_IRIS2_DOMAIN_ENCODE);
    const uint32_t min_w = is_enc ? LIUQIN_IRIS2_ENC_MIN_W : LIUQIN_IRIS2_DEC_MIN_W;
    const uint32_t min_h = is_enc ? LIUQIN_IRIS2_ENC_MIN_H : LIUQIN_IRIS2_DEC_MIN_H;
    const uint32_t max_w = is_enc ? LIUQIN_IRIS2_ENC_MAX_W : LIUQIN_IRIS2_DEC_MAX_W;
    const uint32_t max_h = is_enc ? LIUQIN_IRIS2_ENC_MAX_H : LIUQIN_IRIS2_DEC_MAX_H;
    const uint32_t max_fps  = is_enc ? LIUQIN_IRIS2_ENC_MAX_FPS  : LIUQIN_IRIS2_DEC_MAX_FPS;
    const uint32_t max_mbpf = is_enc ? LIUQIN_IRIS2_ENC_MAX_MBPF : LIUQIN_IRIS2_DEC_MAX_MBPF;
    const uint32_t max_mbps = is_enc ? LIUQIN_IRIS2_ENC_MAX_MBPS : LIUQIN_IRIS2_DEC_MAX_MBPS;

    if (cfg->width < min_w || cfg->height < min_h ||
        cfg->width > max_w || cfg->height > max_h ||
        cfg->fps > max_fps) {
        return LIUQIN_IRIS2_ERR_CAPS_EXCEEDED;
    }

    const uint32_t mb_w = lq_div_ceil_u32(cfg->width, 16u);
    const uint32_t mb_h = lq_div_ceil_u32(cfg->height, 16u);
    const uint64_t mbpf64 = (uint64_t)mb_w * (uint64_t)mb_h;
    if (mbpf64 == 0ULL || mbpf64 > (uint64_t)max_mbpf) {
        return LIUQIN_IRIS2_ERR_CAPS_EXCEEDED;
    }
    const uint64_t mbps64 = mbpf64 * (uint64_t)cfg->fps;
    if (mbps64 > (uint64_t)max_mbps) {
        return LIUQIN_IRIS2_ERR_CAPS_EXCEEDED;
    }

    /* Integer-only Iris2 VPP clock calculation matching iris_vpu3x_calculate_frequency */
    const uint64_t cycles_per_mb = is_enc ? (uint64_t)LIUQIN_IRIS2_MB_CYCLES_VPP_ENC
                                          : (uint64_t)LIUQIN_IRIS2_MB_CYCLES_VPP_DEC;
    uint64_t vpp_hz = (mbps64 * cycles_per_mb) / (uint64_t)LIUQIN_IRIS2_NUM_VPP_PIPES;
    const uint64_t fw_vpp_hz = (uint64_t)cfg->fps * (uint64_t)LIUQIN_IRIS2_MB_CYCLES_FW_VPP;
    const uint64_t overhead  = vpp_hz / 20u;
    vpp_hz += (overhead > fw_vpp_hz) ? overhead : fw_vpp_hz;
    /* 1.059 multi-pipe factor */
    vpp_hz += (vpp_hz * 59ULL) / 1000ULL;
    const uint64_t fw_hz = (uint64_t)cfg->fps * (uint64_t)LIUQIN_IRIS2_MB_CYCLES_FW;
    const uint64_t req_hz = (vpp_hz > fw_hz) ? vpp_hz : fw_hz;

    /* Bitstream buffer sizing matching iris_bitstream_buffer_size */
    const uint32_t num_mbs_4k = (4096u / 16u) * (2304u / 16u); /* 36864 */
    uint32_t base_mbs = num_mbs_4k;
    uint32_t div_factor = 2u;
    if ((uint32_t)mbpf64 > num_mbs_4k) {
        base_mbs   = LIUQIN_IRIS2_DEC_MAX_MBPF;
        div_factor = 4u;
    } else if (cfg->codec == LIUQIN_IRIS2_CODEC_VP9) {
        div_factor = 1u;
    }
    const uint64_t raw_bs = ((uint64_t)base_mbs * 256ULL * 3ULL) / (2ULL * (uint64_t)div_factor);
    uint64_t aligned_bs = 0ULL;
    if (!lq_align_up_u64(raw_bs, LIUQIN_IRIS2_PLANE_ALIGN, &aligned_bs) ||
        aligned_bs > UINT32_MAX) {
        return LIUQIN_IRIS2_ERR_BOUNDS;
    }

    out_res->mb_width           = mb_w;
    out_res->mb_height          = mb_h;
    out_res->mbpf               = (uint32_t)mbpf64;
    out_res->mbps               = (uint32_t)mbps64;
    out_res->required_opp_hz    = liuqin_iris2_select_opp_hz(req_hz);
    out_res->bitstream_buf_size = (uint32_t)aligned_bs;
    out_res->hfi_codec          = hfi_cod;
    out_res->hfi_domain         = hfi_dom;
    return LIUQIN_IRIS2_OK;
}

/* =========================================================================
 * Multi-Session VideoToolbox Lifecycle State Machine
 * ========================================================================= */

static bool lq_core_has_inflight_work(const LiuqinIris2Core *core)
{
    if (core->pending_sys_cmds > 0u) {
        return true;
    }
    for (uint32_t i = 0u; i < LIUQIN_IRIS2_MAX_SESSIONS; ++i) {
        const LiuqinIris2Session *s = &core->sessions[i];
        if (s->active && (s->inflight_inputs > 0u ||
                          s->inflight_outputs > 0u ||
                          s->pending_flush_count > 0u)) {
            return true;
        }
    }
    return false;
}

static void lq_core_note_cmd_activity(LiuqinIris2Core *core, uint64_t now_ns)
{
    if (!lq_core_has_inflight_work(core)) {
        core->last_rsp_ns = now_ns;
    }
    core->last_cmd_ns = now_ns;
}

static void lq_core_recalc_opp(LiuqinIris2Core *core)
{
    if (core->active_sessions == 0u) {
        core->active_opp_hz = 0u;
        return;
    }
    uint64_t max_session_opp = LIUQIN_IRIS2_OPP_HZ_SVS;
    for (uint32_t i = 0u; i < LIUQIN_IRIS2_MAX_SESSIONS; ++i) {
        if (core->sessions[i].active &&
            (uint64_t)core->sessions[i].required_opp_hz > max_session_opp) {
            max_session_opp = core->sessions[i].required_opp_hz;
        }
    }
    /* Aggregate multi-session VPP demand */
    const uint64_t agg_vpp_hz =
        ((uint64_t)core->total_mbps * (uint64_t)LIUQIN_IRIS2_MB_CYCLES_VPP_DEC) /
        (uint64_t)LIUQIN_IRIS2_NUM_VPP_PIPES;
    const uint64_t req = (agg_vpp_hz > max_session_opp) ? agg_vpp_hz : max_session_opp;
    core->active_opp_hz = liuqin_iris2_select_opp_hz(req);
}

static LiuqinIris2Session *lq_find_session_mut(LiuqinIris2Core *core, uint32_t session_id)
{
    if (!core || session_id == 0u) {
        return NULL;
    }
    for (uint32_t i = 0u; i < LIUQIN_IRIS2_MAX_SESSIONS; ++i) {
        if (core->sessions[i].active && core->sessions[i].session_id == session_id) {
            return &core->sessions[i];
        }
    }
    return NULL;
}

static LiuqinIris2Status lq_core_send_cmd(LiuqinIris2Core *core,
                                          const uint8_t *pkt,
                                          uint32_t pkt_len)
{
    const LiuqinIris2Status st =
        liuqin_iris2_ifaceq_write(&core->ifq, LIUQIN_IRIS2_Q_CMD, pkt, pkt_len);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    if (core->has_mmio && core->mmio.write32) {
        const LiuqinIris2Status dst = liuqin_iris2_hw_ring_doorbell(&core->mmio);
        if (dst != LIUQIN_IRIS2_OK) {
            return dst;
        }
    }
    return LIUQIN_IRIS2_OK;
}

static void lq_core_enter_sys_error(LiuqinIris2Core *core, bool is_watchdog)
{
    core->state = LIUQIN_IRIS2_CORE_SYS_ERROR;
    core->sys_error_count++;
    if (is_watchdog) {
        core->watchdog_count++;
    }
    for (uint32_t i = 0u; i < LIUQIN_IRIS2_MAX_SESSIONS; ++i) {
        if (core->sessions[i].active) {
            core->sessions[i].state = LIUQIN_IRIS2_SESS_ERROR;
            core->sessions[i].last_error = LIUQIN_HFI_EVENT_SYS_ERROR;
        }
    }
}

LiuqinIris2Status liuqin_iris2_core_init(LiuqinIris2Core *core,
                                         const LiuqinIris2HwConfig *hw_cfg,
                                         const LiuqinIris2MmioIo *mmio,
                                         void *ifq_mem,
                                         size_t ifq_mem_bytes,
                                         uint32_t per_queue_bytes,
                                         uint64_t watchdog_timeout_ns)
{
    if (!core || !hw_cfg || !ifq_mem) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    LiuqinIris2Status st = liuqin_iris2_validate_hw_config(hw_cfg);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    const size_t req_bytes = liuqin_iris2_ifaceq_required_bytes(per_queue_bytes);
    if (req_bytes == 0u || ifq_mem_bytes < req_bytes) {
        return LIUQIN_IRIS2_ERR_BOUNDS;
    }
    if (!lq_range_within(hw_cfg->qtbl_iova, req_bytes, hw_cfg->iova_base, hw_cfg->iova_limit)) {
        return LIUQIN_IRIS2_ERR_IOVA;
    }
    if (hw_cfg->sfr_iova != 0ULL &&
        lq_ranges_overlap(hw_cfg->qtbl_iova, req_bytes,
                          hw_cfg->sfr_iova, LIUQIN_IRIS2_SFR_SIZE)) {
        return LIUQIN_IRIS2_ERR_OVERLAP;
    }

    lq_memzero(core, sizeof(*core));
    core->hw_cfg = *hw_cfg;
    if (mmio && mmio->read32 && mmio->write32) {
        core->mmio     = *mmio;
        core->has_mmio = true;
    }
    core->watchdog_timeout_ns = (watchdog_timeout_ns != 0ULL)
                                    ? watchdog_timeout_ns
                                    : LIUQIN_IRIS2_DEFAULT_WATCHDOG_NS;
    core->next_session_id = 1u;

    st = liuqin_iris2_ifaceq_init(&core->ifq, ifq_mem, ifq_mem_bytes,
                                  hw_cfg->qtbl_iova, per_queue_bytes);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }

    core->state = LIUQIN_IRIS2_CORE_BOOTED;
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_core_boot_hw(LiuqinIris2Core *core,
                                            uint32_t max_poll_iters,
                                            uint64_t now_ns)
{
    if (!core || !core->ifq.initialized) {
        return LIUQIN_IRIS2_ERR_STATE;
    }
    if (core->state != LIUQIN_IRIS2_CORE_BOOTED &&
        core->state != LIUQIN_IRIS2_CORE_RECOVERING) {
        return LIUQIN_IRIS2_ERR_STATE;
    }

    if (core->has_mmio) {
        uint32_t ctrl_st = 0u;
        const LiuqinIris2Status bst = liuqin_iris2_hw_setup_ifaceq_and_boot(
            &core->mmio, &core->hw_cfg, core->ifq.total_mapped_bytes,
            (max_poll_iters > 0u) ? max_poll_iters : 1000u,
            &core->hw_version, &ctrl_st);
        if (bst != LIUQIN_IRIS2_OK) {
            return bst;
        }
    }

    /* Enqueue HFI_CMD_SYS_INIT + HFI_CMD_SYS_GET_PROPERTY(IMAGE_VERSION) */
    uint8_t pkt_init[16];
    uint8_t pkt_ver[16];
    uint32_t len_init = 0u, len_ver = 0u;
    LiuqinIris2Status st = liuqin_iris2_hfi_encode_sys_init(
        LIUQIN_IRIS2_VIDEO_ARCH_OX, pkt_init, sizeof(pkt_init), &len_init);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    st = liuqin_iris2_hfi_encode_sys_image_version_req(pkt_ver, sizeof(pkt_ver), &len_ver);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }

    lq_core_note_cmd_activity(core, now_ns);
    st = lq_core_send_cmd(core, pkt_init, len_init);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    st = lq_core_send_cmd(core, pkt_ver, len_ver);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }

    core->pending_sys_cmds += 2u;
    core->state = LIUQIN_IRIS2_CORE_BOOTED;
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_core_validate_iova(const LiuqinIris2Core *core,
                                                  uint64_t iova,
                                                  uint32_t byte_len)
{
    if (!core || !core->ifq.initialized) {
        return LIUQIN_IRIS2_ERR_STATE;
    }
    if (iova == 0ULL || byte_len == 0u) {
        return LIUQIN_IRIS2_ERR_IOVA;
    }
    if ((iova & LIUQIN_IRIS2_SMMU_PAGE_MASK) != 0ULL) {
        return LIUQIN_IRIS2_ERR_UNALIGNED;
    }
    uint64_t mapped_len = 0ULL;
    if (!lq_align_up_u64((uint64_t)byte_len, LIUQIN_IRIS2_SMMU_PAGE_SIZE, &mapped_len)) {
        return LIUQIN_IRIS2_ERR_BOUNDS;
    }
    if (!lq_range_within(iova, mapped_len, core->hw_cfg.iova_base, core->hw_cfg.iova_limit)) {
        return LIUQIN_IRIS2_ERR_IOVA;
    }
    if (lq_ranges_overlap(iova, mapped_len,
                          core->ifq.qtbl_iova, core->ifq.total_mapped_bytes)) {
        return LIUQIN_IRIS2_ERR_OVERLAP;
    }
    if (core->hw_cfg.sfr_iova != 0ULL &&
        lq_ranges_overlap(iova, mapped_len,
                          core->hw_cfg.sfr_iova, LIUQIN_IRIS2_SFR_SIZE)) {
        return LIUQIN_IRIS2_ERR_OVERLAP;
    }
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_session_open(LiuqinIris2Core *core,
                                            const LiuqinIris2StreamConfig *cfg,
                                            uint64_t now_ns,
                                            uint32_t *out_session_id)
{
    if (!core || !cfg || !out_session_id) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    *out_session_id = 0u;
    if (core->state == LIUQIN_IRIS2_CORE_SYS_ERROR) {
        return LIUQIN_IRIS2_ERR_SYS_ERROR;
    }
    if (core->state != LIUQIN_IRIS2_CORE_READY) {
        return LIUQIN_IRIS2_ERR_STATE;
    }

    LiuqinIris2CapCheckResult cap_res;
    LiuqinIris2Status st = liuqin_iris2_validate_stream_caps(cfg, &cap_res);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    LiuqinIris2SurfaceLayout lay;
    st = liuqin_iris2_calc_surface_layout(cfg->width, cfg->height, cfg->pixel_format, &lay);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }

    /* Enforce aggregate SM8475 Iris2 core macroblock & throughput limits */
    if ((uint64_t)core->total_mbpf + (uint64_t)cap_res.mbpf > LIUQIN_IRIS2_CORE_MAX_MBPF ||
        (uint64_t)core->total_mbps + (uint64_t)cap_res.mbps > LIUQIN_IRIS2_CORE_MAX_MBPS) {
        return LIUQIN_IRIS2_ERR_CAPS_EXCEEDED;
    }

    /* Locate free session slot */
    LiuqinIris2Session *slot = NULL;
    for (uint32_t i = 0u; i < LIUQIN_IRIS2_MAX_SESSIONS; ++i) {
        if (!core->sessions[i].active) {
            slot = &core->sessions[i];
            break;
        }
    }
    if (!slot) {
        return LIUQIN_IRIS2_ERR_MAX_SESSIONS;
    }

    /* Verify CMDQ has room for all 4 setup packets before mutating state */
    uint32_t free_b = 0u;
    st = liuqin_iris2_ifaceq_free_bytes(&core->ifq, LIUQIN_IRIS2_Q_CMD, &free_b);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    if (free_b < 112u) { /* 20 + 32 + 28 + 28 = 108 B */
        return LIUQIN_IRIS2_ERR_QUEUE_FULL;
    }

    uint32_t sid = core->next_session_id;
    if (sid == 0u) {
        sid = 1u;
    }
    core->next_session_id = (sid == UINT32_MAX) ? 1u : (sid + 1u);

    uint8_t pkt[64];
    uint32_t plen = 0u;
    const uint32_t raw_buf_type = (cfg->domain == LIUQIN_IRIS2_DOMAIN_ENCODE)
                                      ? LIUQIN_HFI_BUFFER_INPUT
                                      : LIUQIN_HFI_BUFFER_OUTPUT;

    lq_core_note_cmd_activity(core, now_ns);

    /* 1. SYS_SESSION_INIT */
    st = liuqin_iris2_hfi_encode_session_init(sid, cfg->domain, cfg->codec,
                                              pkt, sizeof(pkt), &plen);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    st = lq_core_send_cmd(core, pkt, plen);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }

    /* 2. FRAME_SIZE property */
    const uint32_t fsz_words[3] = { raw_buf_type, cfg->width, cfg->height };
    st = liuqin_iris2_hfi_encode_session_set_property(
        sid, LIUQIN_HFI_PROP_PARAM_FRAME_SIZE, fsz_words, 3u, pkt, sizeof(pkt), &plen);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    st = lq_core_send_cmd(core, pkt, plen);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }

    /* 3. UNCOMPRESSED_FORMAT_SELECT property */
    const uint32_t fmt_words[2] = { raw_buf_type, lay.hfi_color_format };
    st = liuqin_iris2_hfi_encode_session_set_property(
        sid, LIUQIN_HFI_PROP_PARAM_UNCOMPRESSED_FMT, fmt_words, 2u, pkt, sizeof(pkt), &plen);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    st = lq_core_send_cmd(core, pkt, plen);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }

    /* 4. PIXEL_BITDEPTH property */
    const uint32_t bd_words[2] = { raw_buf_type, lay.bit_depth };
    st = liuqin_iris2_hfi_encode_session_set_property(
        sid, LIUQIN_HFI_PROP_PARAM_VDEC_PIXEL_BITDEPTH, bd_words, 2u, pkt, sizeof(pkt), &plen);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    st = lq_core_send_cmd(core, pkt, plen);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }

    lq_memzero(slot, sizeof(*slot));
    slot->active             = true;
    slot->session_id         = sid;
    slot->state              = LIUQIN_IRIS2_SESS_OPEN;
    slot->cfg                = *cfg;
    slot->layout             = lay;
    slot->mbpf               = cap_res.mbpf;
    slot->mbps               = cap_res.mbps;
    slot->required_opp_hz    = cap_res.required_opp_hz;
    slot->min_output_buffers = (cfg->min_output_buffers > 0u) ? cfg->min_output_buffers : 4u;
    slot->last_activity_ns   = now_ns;

    core->active_sessions++;
    core->total_mbpf += cap_res.mbpf;
    core->total_mbps += cap_res.mbps;
    lq_core_recalc_opp(core);

    *out_session_id = sid;
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_session_load_resources(LiuqinIris2Core *core,
                                                      uint32_t session_id,
                                                      uint64_t now_ns)
{
    if (!core) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    if (core->state == LIUQIN_IRIS2_CORE_SYS_ERROR) {
        return LIUQIN_IRIS2_ERR_SYS_ERROR;
    }
    if (core->state != LIUQIN_IRIS2_CORE_READY) {
        return LIUQIN_IRIS2_ERR_STATE;
    }
    LiuqinIris2Session *s = lq_find_session_mut(core, session_id);
    if (!s) {
        return LIUQIN_IRIS2_ERR_NO_SESSION;
    }
    if (s->state != LIUQIN_IRIS2_SESS_OPEN && s->state != LIUQIN_IRIS2_SESS_STOPPED) {
        return LIUQIN_IRIS2_ERR_STATE;
    }

    uint8_t pkt[16];
    uint32_t plen = 0u;
    LiuqinIris2Status st = liuqin_iris2_hfi_encode_session_cmd(
        LIUQIN_HFI_CMD_SESSION_LOAD_RESOURCES, session_id, pkt, sizeof(pkt), &plen);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    lq_core_note_cmd_activity(core, now_ns);
    st = lq_core_send_cmd(core, pkt, plen);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    s->state            = LIUQIN_IRIS2_SESS_LOADED;
    s->last_activity_ns = now_ns;
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_session_start(LiuqinIris2Core *core,
                                             uint32_t session_id,
                                             uint64_t now_ns)
{
    if (!core) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    if (core->state == LIUQIN_IRIS2_CORE_SYS_ERROR) {
        return LIUQIN_IRIS2_ERR_SYS_ERROR;
    }
    if (core->state != LIUQIN_IRIS2_CORE_READY) {
        return LIUQIN_IRIS2_ERR_STATE;
    }
    LiuqinIris2Session *s = lq_find_session_mut(core, session_id);
    if (!s) {
        return LIUQIN_IRIS2_ERR_NO_SESSION;
    }
    if (s->state != LIUQIN_IRIS2_SESS_LOADED && s->state != LIUQIN_IRIS2_SESS_STOPPED) {
        return LIUQIN_IRIS2_ERR_STATE;
    }

    uint8_t pkt[16];
    uint32_t plen = 0u;
    LiuqinIris2Status st = liuqin_iris2_hfi_encode_session_cmd(
        LIUQIN_HFI_CMD_SESSION_START, session_id, pkt, sizeof(pkt), &plen);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    lq_core_note_cmd_activity(core, now_ns);
    st = lq_core_send_cmd(core, pkt, plen);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    s->state            = LIUQIN_IRIS2_SESS_RUNNING;
    s->last_activity_ns = now_ns;
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_session_queue_input(LiuqinIris2Core *core,
                                                   const LiuqinIris2BufferCmd *cmd,
                                                   uint64_t now_ns)
{
    if (!core || !cmd) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    if (core->state == LIUQIN_IRIS2_CORE_SYS_ERROR) {
        return LIUQIN_IRIS2_ERR_SYS_ERROR;
    }
    if (core->state != LIUQIN_IRIS2_CORE_READY) {
        return LIUQIN_IRIS2_ERR_STATE;
    }
    LiuqinIris2Session *s = lq_find_session_mut(core, cmd->session_id);
    if (!s) {
        return LIUQIN_IRIS2_ERR_NO_SESSION;
    }
    if (s->state != LIUQIN_IRIS2_SESS_RUNNING) {
        return LIUQIN_IRIS2_ERR_STATE;
    }

    LiuqinIris2Status st = liuqin_iris2_core_validate_iova(core, cmd->iova, cmd->alloc_len);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    if (cmd->extradata_iova != 0ULL) {
        st = liuqin_iris2_core_validate_iova(core, cmd->extradata_iova,
                                             LIUQIN_IRIS2_SMMU_PAGE_SIZE);
        if (st != LIUQIN_IRIS2_OK) {
            return st;
        }
    }

    /* Encode inputs MUST hold the full uncompressed surface layout */
    LiuqinIris2BufferCmd adj = *cmd;
    if (s->cfg.domain == LIUQIN_IRIS2_DOMAIN_ENCODE) {
        adj.uncompressed = true;
        if ((uint64_t)cmd->alloc_len < s->layout.total_size) {
            return LIUQIN_IRIS2_ERR_BOUNDS;
        }
    } else {
        adj.uncompressed = false;
    }

    uint8_t pkt[64];
    uint32_t plen = 0u;
    st = liuqin_iris2_hfi_encode_empty_buffer(&adj, pkt, sizeof(pkt), &plen);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }

    lq_core_note_cmd_activity(core, now_ns);
    st = lq_core_send_cmd(core, pkt, plen);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    s->inflight_inputs++;
    s->last_activity_ns = now_ns;
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_session_queue_output(LiuqinIris2Core *core,
                                                    const LiuqinIris2BufferCmd *cmd,
                                                    uint64_t now_ns)
{
    if (!core || !cmd) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    if (core->state == LIUQIN_IRIS2_CORE_SYS_ERROR) {
        return LIUQIN_IRIS2_ERR_SYS_ERROR;
    }
    if (core->state != LIUQIN_IRIS2_CORE_READY) {
        return LIUQIN_IRIS2_ERR_STATE;
    }
    LiuqinIris2Session *s = lq_find_session_mut(core, cmd->session_id);
    if (!s) {
        return LIUQIN_IRIS2_ERR_NO_SESSION;
    }
    if (s->state != LIUQIN_IRIS2_SESS_RUNNING && s->state != LIUQIN_IRIS2_SESS_DRAINING) {
        return LIUQIN_IRIS2_ERR_STATE;
    }

    LiuqinIris2Status st = liuqin_iris2_core_validate_iova(core, cmd->iova, cmd->alloc_len);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    if (cmd->extradata_iova != 0ULL) {
        st = liuqin_iris2_core_validate_iova(core, cmd->extradata_iova,
                                             LIUQIN_IRIS2_SMMU_PAGE_SIZE);
        if (st != LIUQIN_IRIS2_OK) {
            return st;
        }
    }

    /* Decode outputs MUST be >= aligned surface layout size */
    if (s->cfg.domain == LIUQIN_IRIS2_DOMAIN_DECODE &&
        (uint64_t)cmd->alloc_len < s->layout.total_size) {
        return LIUQIN_IRIS2_ERR_BOUNDS;
    }

    uint8_t pkt[48];
    uint32_t plen = 0u;
    st = liuqin_iris2_hfi_encode_fill_buffer(cmd, pkt, sizeof(pkt), &plen);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }

    lq_core_note_cmd_activity(core, now_ns);
    st = lq_core_send_cmd(core, pkt, plen);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    s->inflight_outputs++;
    s->last_activity_ns = now_ns;
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_session_flush(LiuqinIris2Core *core,
                                             uint32_t session_id,
                                             uint32_t flush_type,
                                             uint64_t now_ns)
{
    if (!core) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    if (core->state == LIUQIN_IRIS2_CORE_SYS_ERROR) {
        return LIUQIN_IRIS2_ERR_SYS_ERROR;
    }
    if (core->state != LIUQIN_IRIS2_CORE_READY) {
        return LIUQIN_IRIS2_ERR_STATE;
    }
    LiuqinIris2Session *s = lq_find_session_mut(core, session_id);
    if (!s) {
        return LIUQIN_IRIS2_ERR_NO_SESSION;
    }
    if (s->state != LIUQIN_IRIS2_SESS_RUNNING && s->state != LIUQIN_IRIS2_SESS_DRAINING) {
        return LIUQIN_IRIS2_ERR_STATE;
    }

    uint8_t pkt[16];
    uint32_t plen = 0u;
    LiuqinIris2Status st = liuqin_iris2_hfi_encode_session_flush(
        session_id, flush_type, pkt, sizeof(pkt), &plen);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    lq_core_note_cmd_activity(core, now_ns);
    st = lq_core_send_cmd(core, pkt, plen);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    s->state = LIUQIN_IRIS2_SESS_DRAINING;
    s->pending_flush_count++;
    s->last_activity_ns = now_ns;
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_session_reconfigure(LiuqinIris2Core *core,
                                                   uint32_t session_id,
                                                   uint64_t now_ns)
{
    if (!core) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    if (core->state == LIUQIN_IRIS2_CORE_SYS_ERROR) {
        return LIUQIN_IRIS2_ERR_SYS_ERROR;
    }
    if (core->state != LIUQIN_IRIS2_CORE_READY) {
        return LIUQIN_IRIS2_ERR_STATE;
    }
    LiuqinIris2Session *s = lq_find_session_mut(core, session_id);
    if (!s) {
        return LIUQIN_IRIS2_ERR_NO_SESSION;
    }
    if (!s->reconfig_pending ||
        (s->state != LIUQIN_IRIS2_SESS_DRAINING && s->state != LIUQIN_IRIS2_SESS_STOPPED)) {
        return LIUQIN_IRIS2_ERR_STATE;
    }
    if (s->pending_flush_count != 0u || s->inflight_outputs != 0u) {
        return LIUQIN_IRIS2_ERR_STATE;
    }

    LiuqinIris2StreamConfig new_cfg = s->cfg;
    new_cfg.width        = s->pending_layout.width;
    new_cfg.height       = s->pending_layout.height;
    new_cfg.pixel_format = s->pending_layout.format;
    if (s->pending_layout.bit_depth == 10u && new_cfg.codec == LIUQIN_IRIS2_CODEC_HEVC) {
        new_cfg.codec = LIUQIN_IRIS2_CODEC_HEVC_10BIT;
    }

    LiuqinIris2CapCheckResult cap_res;
    LiuqinIris2Status st = liuqin_iris2_validate_stream_caps(&new_cfg, &cap_res);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    const uint64_t new_total_mbpf = (uint64_t)(core->total_mbpf - s->mbpf) + (uint64_t)cap_res.mbpf;
    const uint64_t new_total_mbps = (uint64_t)(core->total_mbps - s->mbps) + (uint64_t)cap_res.mbps;
    if (new_total_mbpf > LIUQIN_IRIS2_CORE_MAX_MBPF ||
        new_total_mbps > LIUQIN_IRIS2_CORE_MAX_MBPS) {
        return LIUQIN_IRIS2_ERR_CAPS_EXCEEDED;
    }

    uint32_t free_b = 0u;
    st = liuqin_iris2_ifaceq_free_bytes(&core->ifq, LIUQIN_IRIS2_Q_CMD, &free_b);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    if (free_b < 112u) {
        return LIUQIN_IRIS2_ERR_QUEUE_FULL;
    }

    uint8_t pkt[64];
    uint32_t plen = 0u;
    const uint32_t new_min_bufs = (s->pending_seq.has_dpb_count && s->pending_seq.dpb_min_count > 0u)
                                      ? s->pending_seq.dpb_min_count
                                      : s->min_output_buffers;

    lq_core_note_cmd_activity(core, now_ns);

    const uint32_t fsz_words[3] = { LIUQIN_HFI_BUFFER_OUTPUT, new_cfg.width, new_cfg.height };
    st = liuqin_iris2_hfi_encode_session_set_property(
        session_id, LIUQIN_HFI_PROP_PARAM_FRAME_SIZE, fsz_words, 3u, pkt, sizeof(pkt), &plen);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    st = lq_core_send_cmd(core, pkt, plen);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }

    const uint32_t fmt_words[2] = { LIUQIN_HFI_BUFFER_OUTPUT, s->pending_layout.hfi_color_format };
    st = liuqin_iris2_hfi_encode_session_set_property(
        session_id, LIUQIN_HFI_PROP_PARAM_UNCOMPRESSED_FMT, fmt_words, 2u, pkt, sizeof(pkt), &plen);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    st = lq_core_send_cmd(core, pkt, plen);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }

    const uint32_t cnt_words[3] = { LIUQIN_HFI_BUFFER_OUTPUT, new_min_bufs, new_min_bufs };
    st = liuqin_iris2_hfi_encode_session_set_property(
        session_id, LIUQIN_HFI_PROP_PARAM_BUF_COUNT_ACTUAL, cnt_words, 3u, pkt, sizeof(pkt), &plen);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    st = lq_core_send_cmd(core, pkt, plen);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }

    st = liuqin_iris2_hfi_encode_session_cmd(LIUQIN_HFI_CMD_SESSION_CONTINUE,
                                             session_id, pkt, sizeof(pkt), &plen);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    st = lq_core_send_cmd(core, pkt, plen);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }

    core->total_mbpf        = (uint32_t)new_total_mbpf;
    core->total_mbps        = (uint32_t)new_total_mbps;
    s->cfg                  = new_cfg;
    s->layout               = s->pending_layout;
    s->mbpf                 = cap_res.mbpf;
    s->mbps                 = cap_res.mbps;
    s->required_opp_hz      = cap_res.required_opp_hz;
    s->min_output_buffers   = new_min_bufs;
    s->reconfig_pending     = false;
    s->state                = LIUQIN_IRIS2_SESS_RUNNING;
    s->last_activity_ns     = now_ns;
    lq_core_recalc_opp(core);
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_session_stop(LiuqinIris2Core *core,
                                            uint32_t session_id,
                                            uint64_t now_ns)
{
    if (!core) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    if (core->state == LIUQIN_IRIS2_CORE_SYS_ERROR) {
        return LIUQIN_IRIS2_ERR_SYS_ERROR;
    }
    if (core->state != LIUQIN_IRIS2_CORE_READY) {
        return LIUQIN_IRIS2_ERR_STATE;
    }
    LiuqinIris2Session *s = lq_find_session_mut(core, session_id);
    if (!s) {
        return LIUQIN_IRIS2_ERR_NO_SESSION;
    }
    if (s->state != LIUQIN_IRIS2_SESS_RUNNING &&
        s->state != LIUQIN_IRIS2_SESS_DRAINING &&
        s->state != LIUQIN_IRIS2_SESS_LOADED) {
        return LIUQIN_IRIS2_ERR_STATE;
    }

    uint8_t pkt[16];
    uint32_t plen = 0u;
    LiuqinIris2Status st = liuqin_iris2_hfi_encode_session_cmd(
        LIUQIN_HFI_CMD_SESSION_STOP, session_id, pkt, sizeof(pkt), &plen);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    lq_core_note_cmd_activity(core, now_ns);
    st = lq_core_send_cmd(core, pkt, plen);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }
    s->state               = LIUQIN_IRIS2_SESS_STOPPED;
    s->inflight_inputs     = 0u;
    s->inflight_outputs    = 0u;
    s->pending_flush_count = 0u;
    s->last_activity_ns    = now_ns;
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_session_close(LiuqinIris2Core *core,
                                             uint32_t session_id,
                                             uint64_t now_ns)
{
    if (!core) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    LiuqinIris2Session *s = lq_find_session_mut(core, session_id);
    if (!s) {
        return LIUQIN_IRIS2_ERR_NO_SESSION;
    }

    if (core->state == LIUQIN_IRIS2_CORE_READY) {
        uint8_t pkt[16];
        uint32_t plen = 0u;
        const LiuqinIris2Status est = liuqin_iris2_hfi_encode_session_cmd(
            LIUQIN_HFI_CMD_SYS_SESSION_END, session_id, pkt, sizeof(pkt), &plen);
        if (est == LIUQIN_IRIS2_OK) {
            lq_core_note_cmd_activity(core, now_ns);
            (void)lq_core_send_cmd(core, pkt, plen);
        }
    }

    if (core->total_mbpf >= s->mbpf) {
        core->total_mbpf -= s->mbpf;
    } else {
        core->total_mbpf = 0u;
    }
    if (core->total_mbps >= s->mbps) {
        core->total_mbps -= s->mbps;
    } else {
        core->total_mbps = 0u;
    }
    if (core->active_sessions > 0u) {
        core->active_sessions--;
    }

    lq_memzero(s, sizeof(*s));
    s->state = LIUQIN_IRIS2_SESS_CLOSED;
    lq_core_recalc_opp(core);
    return LIUQIN_IRIS2_OK;
}

const LiuqinIris2Session *liuqin_iris2_session_find(const LiuqinIris2Core *core,
                                                    uint32_t session_id)
{
    if (!core || session_id == 0u) {
        return NULL;
    }
    for (uint32_t i = 0u; i < LIUQIN_IRIS2_MAX_SESSIONS; ++i) {
        if (core->sessions[i].active && core->sessions[i].session_id == session_id) {
            return &core->sessions[i];
        }
    }
    return NULL;
}

static LiuqinIris2Status lq_handle_seq_changed_event(LiuqinIris2Core *core,
                                                     LiuqinIris2Session *s,
                                                     const LiuqinIris2EventNotify *evt,
                                                     uint64_t now_ns)
{
    if (!evt->seq.has_frame_size || s->cfg.domain != LIUQIN_IRIS2_DOMAIN_DECODE) {
        s->state      = LIUQIN_IRIS2_SESS_ERROR;
        s->last_error = LIUQIN_HFI_EVENT_SESSION_ERROR;
        return LIUQIN_IRIS2_ERR_BAD_PACKET;
    }

    const uint32_t new_bd = evt->seq.has_bit_depth ? evt->seq.bit_depth : s->layout.bit_depth;
    if (new_bd != 8u && new_bd != 10u) {
        s->state      = LIUQIN_IRIS2_SESS_ERROR;
        s->last_error = LIUQIN_HFI_EVENT_SESSION_ERROR;
        return LIUQIN_IRIS2_ERR_UNSUPPORTED;
    }

    /* Preserve UBWC preference across dynamic bit-depth/resolution switch */
    LiuqinIris2PixelFormat new_fmt = s->cfg.pixel_format;
    if (new_bd == 10u) {
        new_fmt = s->layout.is_ubwc ? LIUQIN_IRIS2_PIXFMT_TP10_UBWC : LIUQIN_IRIS2_PIXFMT_P010;
    } else {
        new_fmt = s->layout.is_ubwc ? LIUQIN_IRIS2_PIXFMT_NV12_UBWC : LIUQIN_IRIS2_PIXFMT_NV12;
    }

    LiuqinIris2SurfaceLayout new_lay;
    LiuqinIris2Status st =
        liuqin_iris2_calc_surface_layout(evt->seq.width, evt->seq.height, new_fmt, &new_lay);
    if (st != LIUQIN_IRIS2_OK) {
        s->state      = LIUQIN_IRIS2_SESS_ERROR;
        s->last_error = LIUQIN_HFI_EVENT_SESSION_ERROR;
        return st;
    }

    LiuqinIris2StreamConfig probe_cfg = s->cfg;
    probe_cfg.width        = evt->seq.width;
    probe_cfg.height       = evt->seq.height;
    probe_cfg.pixel_format = new_fmt;
    if (new_bd == 10u && probe_cfg.codec == LIUQIN_IRIS2_CODEC_HEVC) {
        probe_cfg.codec = LIUQIN_IRIS2_CODEC_HEVC_10BIT;
    }
    LiuqinIris2CapCheckResult cap_res;
    st = liuqin_iris2_validate_stream_caps(&probe_cfg, &cap_res);
    if (st != LIUQIN_IRIS2_OK) {
        s->state      = LIUQIN_IRIS2_SESS_ERROR;
        s->last_error = LIUQIN_HFI_EVENT_SESSION_ERROR;
        return st;
    }

    s->pending_seq      = evt->seq;
    s->pending_layout   = new_lay;
    s->reconfig_pending = true;
    s->state            = LIUQIN_IRIS2_SESS_DRAINING;
    s->last_activity_ns = now_ns;

    /* Auto-issue HFI_CMD_SESSION_FLUSH(OUTPUT) matching iris_hfi_gen1_event_seq_changed */
    uint8_t flush_pkt[16];
    uint32_t plen = 0u;
    st = liuqin_iris2_hfi_encode_session_flush(s->session_id, LIUQIN_HFI_FLUSH_OUTPUT,
                                               flush_pkt, sizeof(flush_pkt), &plen);
    if (st == LIUQIN_IRIS2_OK) {
        if (lq_core_send_cmd(core, flush_pkt, plen) == LIUQIN_IRIS2_OK) {
            s->pending_flush_count++;
        }
    }
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_core_process_one_msg(LiuqinIris2Core *core,
                                                    uint64_t now_ns,
                                                    LiuqinIris2HfiDecodedPacket *out_pkt)
{
    if (!core || !core->ifq.initialized) {
        return LIUQIN_IRIS2_ERR_STATE;
    }

    uint8_t raw[LIUQIN_IRIS2_MAX_PKT_SIZE];
    uint32_t raw_len = 0u;
    LiuqinIris2Status st = liuqin_iris2_ifaceq_read(&core->ifq, LIUQIN_IRIS2_Q_MSG,
                                                    raw, (uint32_t)sizeof(raw), &raw_len);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }

    LiuqinIris2HfiDecodedPacket dec;
    st = liuqin_iris2_hfi_decode_packet(raw, raw_len, &dec);
    if (st != LIUQIN_IRIS2_OK) {
        return st;
    }

    core->last_rsp_ns = now_ns;

    switch (dec.pkt_type) {
    case LIUQIN_HFI_MSG_SYS_INIT:
        if (core->pending_sys_cmds > 0u) {
            core->pending_sys_cmds--;
        }
        if (dec.error_type == LIUQIN_HFI_ERR_NONE) {
            core->state = LIUQIN_IRIS2_CORE_READY;
        } else {
            lq_core_enter_sys_error(core, false);
        }
        break;

    case LIUQIN_HFI_MSG_SYS_PROPERTY_INFO:
        if (core->pending_sys_cmds > 0u) {
            core->pending_sys_cmds--;
        }
        if (dec.u.sys_prop.property_id == LIUQIN_HFI_PROP_SYS_IMAGE_VERSION) {
            lq_strlcpy(core->fw_version, dec.u.sys_prop.fw_version, sizeof(core->fw_version));
        }
        break;

    case LIUQIN_HFI_MSG_SYS_PC_PREP:
        if (dec.error_type == LIUQIN_HFI_ERR_NONE) {
            core->state = LIUQIN_IRIS2_CORE_POWER_COLLAPSED;
        }
        break;

    case LIUQIN_HFI_MSG_SYS_SESSION_INIT:
    case LIUQIN_HFI_MSG_SESSION_LOAD_RESOURCES:
    case LIUQIN_HFI_MSG_SESSION_START:
    case LIUQIN_HFI_MSG_SESSION_STOP: {
        LiuqinIris2Session *s = lq_find_session_mut(core, dec.session_id);
        if (s) {
            s->last_activity_ns = now_ns;
            if (dec.error_type != LIUQIN_HFI_ERR_NONE) {
                s->state      = LIUQIN_IRIS2_SESS_ERROR;
                s->last_error = dec.error_type;
            }
        }
        break;
    }

    case LIUQIN_HFI_MSG_SESSION_FLUSH: {
        LiuqinIris2Session *s = lq_find_session_mut(core, dec.session_id);
        if (s) {
            s->last_activity_ns = now_ns;
            if (dec.error_type != LIUQIN_HFI_ERR_NONE) {
                s->state      = LIUQIN_IRIS2_SESS_ERROR;
                s->last_error = dec.error_type;
            } else {
                if (s->pending_flush_count > 0u) {
                    s->pending_flush_count--;
                }
                if (dec.u.flush.flush_type == LIUQIN_HFI_FLUSH_INPUT ||
                    dec.u.flush.flush_type == LIUQIN_HFI_FLUSH_ALL) {
                    s->inflight_inputs = 0u;
                }
                if (dec.u.flush.flush_type == LIUQIN_HFI_FLUSH_OUTPUT ||
                    dec.u.flush.flush_type == LIUQIN_HFI_FLUSH_OUTPUT2 ||
                    dec.u.flush.flush_type == LIUQIN_HFI_FLUSH_ALL) {
                    s->inflight_outputs = 0u;
                }
                if (s->pending_flush_count == 0u && !s->reconfig_pending &&
                    s->state == LIUQIN_IRIS2_SESS_DRAINING) {
                    s->state = LIUQIN_IRIS2_SESS_RUNNING;
                }
            }
        }
        break;
    }

    case LIUQIN_HFI_MSG_SESSION_EMPTY_BUFFER: {
        LiuqinIris2Session *s = lq_find_session_mut(core, dec.session_id);
        if (s) {
            s->last_activity_ns = now_ns;
            if (s->inflight_inputs > 0u) {
                s->inflight_inputs--;
            }
            if (dec.error_type == LIUQIN_HFI_ERR_NONE) {
                s->frames_in_done++;
            } else {
                s->last_error = dec.error_type;
            }
        }
        break;
    }

    case LIUQIN_HFI_MSG_SESSION_FILL_BUFFER: {
        LiuqinIris2Session *s = lq_find_session_mut(core, dec.session_id);
        if (s) {
            s->last_activity_ns = now_ns;
            if (s->inflight_outputs > 0u) {
                s->inflight_outputs--;
            }
            if (dec.error_type == LIUQIN_HFI_ERR_NONE) {
                s->frames_out_done++;
                if (s->cfg.domain == LIUQIN_IRIS2_DOMAIN_DECODE) {
                    core->total_frames_decoded++;
                } else {
                    core->total_frames_encoded++;
                }
            } else {
                s->last_error = dec.error_type;
            }
        }
        break;
    }

    case LIUQIN_HFI_MSG_EVENT_NOTIFY:
        if (dec.u.event.event_id == LIUQIN_HFI_EVENT_SYS_ERROR) {
            lq_core_enter_sys_error(core, false);
        } else if (dec.u.event.event_id == LIUQIN_HFI_EVENT_SESSION_ERROR) {
            LiuqinIris2Session *s = lq_find_session_mut(core, dec.session_id);
            if (s) {
                s->state      = LIUQIN_IRIS2_SESS_ERROR;
                s->last_error = dec.u.event.event_data1;
            }
        } else if (dec.u.event.event_id == LIUQIN_HFI_EVENT_SESSION_SEQ_CHANGED) {
            LiuqinIris2Session *s = lq_find_session_mut(core, dec.session_id);
            if (s) {
                (void)lq_handle_seq_changed_event(core, s, &dec.u.event, now_ns);
            }
        }
        break;

    default:
        break;
    }

    if (out_pkt) {
        *out_pkt = dec;
    }
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_core_process_all_msgs(LiuqinIris2Core *core,
                                                     uint64_t now_ns,
                                                     uint32_t *out_count)
{
    if (!core) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    uint32_t count = 0u;
    for (uint32_t iter = 0u; iter < 256u; ++iter) {
        const LiuqinIris2Status st = liuqin_iris2_core_process_one_msg(core, now_ns, NULL);
        if (st == LIUQIN_IRIS2_ERR_QUEUE_EMPTY) {
            break;
        }
        if (st != LIUQIN_IRIS2_OK) {
            if (out_count) {
                *out_count = count;
            }
            return st;
        }
        count++;
    }
    if (out_count) {
        *out_count = count;
    }
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_core_handle_irq(LiuqinIris2Core *core,
                                               uint64_t now_ns,
                                               uint32_t *out_msgs_processed,
                                               bool *out_watchdog_tripped)
{
    if (!core) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    if (out_msgs_processed) {
        *out_msgs_processed = 0u;
    }
    if (out_watchdog_tripped) {
        *out_watchdog_tripped = false;
    }

    bool wd = false;
    if (core->has_mmio) {
        uint32_t intr_st = 0u;
        const LiuqinIris2Status ist = liuqin_iris2_hw_service_irq(&core->mmio, &intr_st, &wd);
        if (ist != LIUQIN_IRIS2_OK) {
            return ist;
        }
        if (wd) {
            lq_core_enter_sys_error(core, true);
            if (out_watchdog_tripped) {
                *out_watchdog_tripped = true;
            }
            return LIUQIN_IRIS2_ERR_WATCHDOG;
        }
    }

    return liuqin_iris2_core_process_all_msgs(core, now_ns, out_msgs_processed);
}

LiuqinIris2Status liuqin_iris2_core_poll_watchdog(LiuqinIris2Core *core,
                                                  uint64_t now_ns,
                                                  bool *out_tripped)
{
    if (!core) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    if (out_tripped) {
        *out_tripped = false;
    }
    if (core->state == LIUQIN_IRIS2_CORE_SYS_ERROR) {
        if (out_tripped) {
            *out_tripped = true;
        }
        return LIUQIN_IRIS2_ERR_SYS_ERROR;
    }
    if (core->state != LIUQIN_IRIS2_CORE_READY && core->state != LIUQIN_IRIS2_CORE_BOOTED) {
        return LIUQIN_IRIS2_OK;
    }
    if (!lq_core_has_inflight_work(core)) {
        return LIUQIN_IRIS2_OK;
    }
    if (now_ns > core->last_rsp_ns &&
        (now_ns - core->last_rsp_ns) >= core->watchdog_timeout_ns) {
        lq_core_enter_sys_error(core, true);
        if (out_tripped) {
            *out_tripped = true;
        }
        return LIUQIN_IRIS2_ERR_WATCHDOG;
    }
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_iris2_core_recover(LiuqinIris2Core *core,
                                            uint32_t max_poll_iters,
                                            uint64_t now_ns)
{
    if (!core || !core->ifq.initialized) {
        return LIUQIN_IRIS2_ERR_STATE;
    }

    core->state = LIUQIN_IRIS2_CORE_RECOVERING;

    if (core->has_mmio) {
        const LiuqinIris2Status rst = liuqin_iris2_hw_soft_reset(
            &core->mmio, (max_poll_iters > 0u) ? max_poll_iters : 100u);
        if (rst != LIUQIN_IRIS2_OK) {
            core->state = LIUQIN_IRIS2_CORE_SYS_ERROR;
            return rst;
        }
    }

    /* Tear down all faulted sessions and zero circular queues cleanly */
    lq_memzero(core->sessions, sizeof(core->sessions));
    core->active_sessions  = 0u;
    core->total_mbpf       = 0u;
    core->total_mbps       = 0u;
    core->active_opp_hz    = 0u;
    core->pending_sys_cmds = 0u;
    core->fw_version[0]    = '\0';

    liuqin_iris2_ifaceq_reset(&core->ifq);

    const LiuqinIris2Status bst = liuqin_iris2_core_boot_hw(core, max_poll_iters, now_ns);
    if (bst != LIUQIN_IRIS2_OK) {
        core->state = LIUQIN_IRIS2_CORE_SYS_ERROR;
        return bst;
    }

    core->recovery_epoch++;
    return LIUQIN_IRIS2_OK;
}
