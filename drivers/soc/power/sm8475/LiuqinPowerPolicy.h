/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Qualcomm SM8475 (Xiaomi Pad 6 Pro, liuqin) Phase 2 Power Policy Foundation:
 *   1. ADSP PAS1 reserved-memory validation (0x9fd00000 + 0x3100000) and ELF32
 *      segment bounds / non-overlap verifier before TZ PAS authentication.
 *   2. SM8475 3-cluster CPU DVFS & thermal mitigation state machine
 *      (4x Kryo Silver A510 + 3x Kryo Gold A710 + 1x Kryo Prime X2), Low Power
 *      Mode caps, boot-first-minute background load throttle, and coordinated
 *      ADSP charge-control cooling level (0..15).
 *   3. platform-sleep=1 suspend/resume sequencer, inhibit-lock gating,
 *      wake-source bitmask arbitration (Power Key, Hall Lid, USB-C VBUS,
 *      WCN6855 WoWLAN), and ARM PSCI 1.0 power_state / SYSTEM_SUSPEND validation.
 *
 * Pure freestanding C11/C++17 header: zero dynamic allocation, integer-only
 * arithmetic, compatible with Linux host clang/gcc and arm64e-apple-ios27.0.
 */
#ifndef LIUQIN_POWER_POLICY_H
#define LIUQIN_POWER_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. SM8475 ADSP PAS1 Reserved-Memory & ELF Segment Bounds Verification
 *    Cross-checked against boards/liuqin/liuqin.dts, boards/liuqin/board.toml,
 *    and boards/liuqin/memory-map.json.
 * ============================================================================ */

#define LIUQIN_ADSP_PAS_ID             1u
#define LIUQIN_ADSP_REMOTE_PID         2u
#define LIUQIN_ADSP_CARVEOUT_BASE      0x9FD00000ULL
#define LIUQIN_ADSP_CARVEOUT_SIZE      0x03100000ULL /* 49 MiB */
#define LIUQIN_ADSP_CARVEOUT_END       (LIUQIN_ADSP_CARVEOUT_BASE + LIUQIN_ADSP_CARVEOUT_SIZE)
#define LIUQIN_ADSP_REMOTEPROC_BASE    0x03000000ULL
#define LIUQIN_IPCC_BASE               0x0ED18000ULL
#define LIUQIN_SMEM_BASE               0x80900000ULL
#define LIUQIN_SMEM_SIZE               0x00200000ULL
#define LIUQIN_RAMOOPS_BASE            0xA7000000ULL
#define LIUQIN_RAMOOPS_SIZE            0x00400000ULL
#define LIUQIN_SPLASH_BASE             0xB8000000ULL
#define LIUQIN_SPLASH_SIZE             0x02B00000ULL

/* ELF32 & Qualcomm MDT constants (linux/elf.h & linux/soc/qcom/mdt_loader.h). */
enum {
    LIUQIN_ADSP_PAGE_SIZE        = 4096u,
    LIUQIN_ADSP_MAX_SEGMENTS     = 100u,
    LIUQIN_ELF32_EHDR_SIZE       = 52u,
    LIUQIN_ELF32_PHDR_SIZE       = 32u,
    LIUQIN_ELFCLASS32            = 1u,
    LIUQIN_ELFDATA2LSB           = 1u,
    LIUQIN_EM_QDSP6              = 164u, /* Qualcomm Hexagon DSP */
    LIUQIN_PT_LOAD               = 1u,
    LIUQIN_QCOM_MDT_TYPE_MASK    = (7u << 24),
    LIUQIN_QCOM_MDT_TYPE_HASH    = (2u << 24),
    LIUQIN_QCOM_MDT_RELOCATABLE  = (1u << 27),
};

typedef enum {
    LIUQIN_ADSP_OK                     = 0,
    LIUQIN_ADSP_ERR_NULL               = -1,
    LIUQIN_ADSP_ERR_REGION_MISMATCH    = -2,
    LIUQIN_ADSP_ERR_ELF_TRUNCATED      = -3,
    LIUQIN_ADSP_ERR_ELF_MAGIC          = -4,
    LIUQIN_ADSP_ERR_ELF_CLASS_DATA     = -5,
    LIUQIN_ADSP_ERR_ELF_MACHINE        = -6,
    LIUQIN_ADSP_ERR_PHDR_BOUNDS        = -7,
    LIUQIN_ADSP_ERR_TOO_MANY_SEGMENTS  = -8,
    LIUQIN_ADSP_ERR_NO_LOADABLE        = -9,
    LIUQIN_ADSP_ERR_FILESZ_GT_MEMSZ    = -10,
    LIUQIN_ADSP_ERR_ADDR_OVERFLOW      = -11,
    LIUQIN_ADSP_ERR_OUT_OF_CARVEOUT    = -12,
    LIUQIN_ADSP_ERR_SEGMENT_OVERLAP    = -13,
    LIUQIN_ADSP_ERR_FILE_OFFSET_OOB    = -14,
} LiuqinAdspValidationStatus;

typedef struct {
    uint32_t type;
    uint32_t flags;
    uint64_t offset;
    uint64_t paddr;
    uint64_t filesz;
    uint64_t memsz;
} LiuqinAdspSegment;

typedef struct {
    LiuqinAdspValidationStatus status;
    uint32_t loadable_segments;
    uint32_t hash_segments;
    bool relocatable;
    uint64_t min_paddr;
    uint64_t max_paddr;
    uint64_t image_span;
    int32_t failing_segment;
} LiuqinAdspValidationResult;

static inline uint16_t liuqin_pol_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t liuqin_pol_le32(const uint8_t *p)
{
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline bool liuqin_u64_add_overflow(uint64_t a, uint64_t b, uint64_t *out)
{
    if (b > UINT64_MAX - a) {
        return true;
    }
    *out = a + b;
    return false;
}

static inline bool liuqin_ranges_overlap(uint64_t a_start, uint64_t a_size,
                                         uint64_t b_start, uint64_t b_size)
{
    uint64_t a_end = 0u;
    uint64_t b_end = 0u;
    if (a_size == 0u || b_size == 0u) {
        return false;
    }
    if (liuqin_u64_add_overflow(a_start, a_size, &a_end) ||
        liuqin_u64_add_overflow(b_start, b_size, &b_end)) {
        return true;
    }
    return a_start < b_end && b_start < a_end;
}

static inline bool liuqin_adsp_carveout_valid(uint64_t base, uint64_t size)
{
    uint64_t end = 0u;
    if (base != LIUQIN_ADSP_CARVEOUT_BASE || size != LIUQIN_ADSP_CARVEOUT_SIZE) {
        return false;
    }
    if ((base & (LIUQIN_ADSP_PAGE_SIZE - 1u)) != 0u ||
        (size & (LIUQIN_ADSP_PAGE_SIZE - 1u)) != 0u) {
        return false;
    }
    if (liuqin_u64_add_overflow(base, size, &end)) {
        return false;
    }
    /* Ensure zero overlap with SMEM, ramoops, and ABL continuous splash. */
    if (liuqin_ranges_overlap(base, size, LIUQIN_SMEM_BASE, LIUQIN_SMEM_SIZE) ||
        liuqin_ranges_overlap(base, size, LIUQIN_RAMOOPS_BASE, LIUQIN_RAMOOPS_SIZE) ||
        liuqin_ranges_overlap(base, size, LIUQIN_SPLASH_BASE, LIUQIN_SPLASH_SIZE)) {
        return false;
    }
    return true;
}

static inline bool liuqin_adsp_segment_loadable(const LiuqinAdspSegment *seg)
{
    if (!seg || seg->type != LIUQIN_PT_LOAD) {
        return false;
    }
    if ((seg->flags & LIUQIN_QCOM_MDT_TYPE_MASK) == LIUQIN_QCOM_MDT_TYPE_HASH) {
        return false;
    }
    return seg->memsz > 0u;
}

static inline int liuqin_adsp_validate_segments(const LiuqinAdspSegment *segs, size_t count,
                                                uint64_t region_base, uint64_t region_size,
                                                LiuqinAdspValidationResult *out)
{
    LiuqinAdspValidationResult res;
    res.status = LIUQIN_ADSP_OK;
    res.loadable_segments = 0u;
    res.hash_segments = 0u;
    res.relocatable = false;
    res.min_paddr = UINT64_MAX;
    res.max_paddr = 0u;
    res.image_span = 0u;
    res.failing_segment = -1;

    if (!segs || count == 0u) {
        res.status = LIUQIN_ADSP_ERR_NULL;
        if (out) *out = res;
        return (int)res.status;
    }
    if (count > LIUQIN_ADSP_MAX_SEGMENTS) {
        res.status = LIUQIN_ADSP_ERR_TOO_MANY_SEGMENTS;
        if (out) *out = res;
        return (int)res.status;
    }
    if (!liuqin_adsp_carveout_valid(region_base, region_size)) {
        res.status = LIUQIN_ADSP_ERR_REGION_MISMATCH;
        if (out) *out = res;
        return (int)res.status;
    }

    uint64_t region_end = region_base + region_size;
    uint64_t span_starts[LIUQIN_ADSP_MAX_SEGMENTS];
    uint64_t span_ends[LIUQIN_ADSP_MAX_SEGMENTS];
    size_t loaded_count = 0u;

    for (size_t i = 0u; i < count; ++i) {
        const LiuqinAdspSegment *s = &segs[i];
        if ((s->flags & LIUQIN_QCOM_MDT_TYPE_MASK) == LIUQIN_QCOM_MDT_TYPE_HASH) {
            res.hash_segments++;
            continue;
        }
        if (!liuqin_adsp_segment_loadable(s)) {
            continue;
        }
        if (s->filesz > s->memsz) {
            res.status = LIUQIN_ADSP_ERR_FILESZ_GT_MEMSZ;
            res.failing_segment = (int32_t)i;
            if (out) *out = res;
            return (int)res.status;
        }
        uint64_t seg_end = 0u;
        if (liuqin_u64_add_overflow(s->paddr, s->memsz, &seg_end)) {
            res.status = LIUQIN_ADSP_ERR_ADDR_OVERFLOW;
            res.failing_segment = (int32_t)i;
            if (out) *out = res;
            return (int)res.status;
        }
        if ((s->flags & LIUQIN_QCOM_MDT_RELOCATABLE) != 0u) {
            res.relocatable = true;
        }
        if (s->paddr < res.min_paddr) {
            res.min_paddr = s->paddr;
        }
        if (seg_end > res.max_paddr) {
            res.max_paddr = seg_end;
        }
        span_starts[loaded_count] = s->paddr;
        span_ends[loaded_count] = seg_end;
        loaded_count++;
        res.loadable_segments++;
    }

    if (loaded_count == 0u || res.min_paddr >= res.max_paddr) {
        res.status = LIUQIN_ADSP_ERR_NO_LOADABLE;
        if (out) *out = res;
        return (int)res.status;
    }

    /* Page-align total image span upward, checking overflow. */
    uint64_t raw_span = res.max_paddr - res.min_paddr;
    uint64_t aligned_span = 0u;
    if (liuqin_u64_add_overflow(raw_span, (uint64_t)(LIUQIN_ADSP_PAGE_SIZE - 1u), &aligned_span)) {
        res.status = LIUQIN_ADSP_ERR_ADDR_OVERFLOW;
        if (out) *out = res;
        return (int)res.status;
    }
    aligned_span &= ~((uint64_t)LIUQIN_ADSP_PAGE_SIZE - 1u);
    res.image_span = aligned_span;

    /* Bounds check against the SM8475 ADSP carveout [0x9FD00000, 0xA2E00000). */
    if (res.relocatable) {
        if (aligned_span > region_size) {
            res.status = LIUQIN_ADSP_ERR_OUT_OF_CARVEOUT;
            if (out) *out = res;
            return (int)res.status;
        }
    } else {
        for (size_t i = 0u; i < loaded_count; ++i) {
            if (span_starts[i] < region_base || span_ends[i] > region_end) {
                res.status = LIUQIN_ADSP_ERR_OUT_OF_CARVEOUT;
                res.failing_segment = (int32_t)i;
                if (out) *out = res;
                return (int)res.status;
            }
        }
    }

    /* Reject any overlapping loadable segments before handing off to TZ PAS auth. */
    for (size_t i = 0u; i < loaded_count; ++i) {
        for (size_t j = i + 1u; j < loaded_count; ++j) {
            if (span_starts[i] < span_ends[j] && span_starts[j] < span_ends[i]) {
                res.status = LIUQIN_ADSP_ERR_SEGMENT_OVERLAP;
                res.failing_segment = (int32_t)j;
                if (out) *out = res;
                return (int)res.status;
            }
        }
    }

    if (out) *out = res;
    return (int)LIUQIN_ADSP_OK;
}

static inline int liuqin_adsp_validate_elf32(const uint8_t *elf, size_t elf_len,
                                             uint64_t region_base, uint64_t region_size,
                                             bool split_mdt, LiuqinAdspValidationResult *out)
{
    LiuqinAdspValidationResult res;
    res.status = LIUQIN_ADSP_OK;
    res.loadable_segments = 0u;
    res.hash_segments = 0u;
    res.relocatable = false;
    res.min_paddr = UINT64_MAX;
    res.max_paddr = 0u;
    res.image_span = 0u;
    res.failing_segment = -1;

    if (!elf) {
        res.status = LIUQIN_ADSP_ERR_NULL;
        if (out) *out = res;
        return (int)res.status;
    }
    if (elf_len < LIUQIN_ELF32_EHDR_SIZE) {
        res.status = LIUQIN_ADSP_ERR_ELF_TRUNCATED;
        if (out) *out = res;
        return (int)res.status;
    }
    if (elf[0] != 0x7Fu || elf[1] != 'E' || elf[2] != 'L' || elf[3] != 'F') {
        res.status = LIUQIN_ADSP_ERR_ELF_MAGIC;
        if (out) *out = res;
        return (int)res.status;
    }
    if (elf[4] != LIUQIN_ELFCLASS32 || elf[5] != LIUQIN_ELFDATA2LSB) {
        res.status = LIUQIN_ADSP_ERR_ELF_CLASS_DATA;
        if (out) *out = res;
        return (int)res.status;
    }
    const uint16_t machine = liuqin_pol_le16(elf + 18u);
    if (machine != LIUQIN_EM_QDSP6) {
        res.status = LIUQIN_ADSP_ERR_ELF_MACHINE;
        if (out) *out = res;
        return (int)res.status;
    }

    const uint32_t phoff = liuqin_pol_le32(elf + 28u);
    const uint16_t phentsize = liuqin_pol_le16(elf + 42u);
    const uint16_t phnum = liuqin_pol_le16(elf + 44u);

    if (phentsize != LIUQIN_ELF32_PHDR_SIZE || phnum == 0u) {
        res.status = LIUQIN_ADSP_ERR_PHDR_BOUNDS;
        if (out) *out = res;
        return (int)res.status;
    }
    if (phnum > LIUQIN_ADSP_MAX_SEGMENTS) {
        res.status = LIUQIN_ADSP_ERR_TOO_MANY_SEGMENTS;
        if (out) *out = res;
        return (int)res.status;
    }

    uint64_t ph_bytes = (uint64_t)phnum * (uint64_t)phentsize;
    uint64_t ph_end = 0u;
    if (liuqin_u64_add_overflow((uint64_t)phoff, ph_bytes, &ph_end) || ph_end > (uint64_t)elf_len) {
        res.status = LIUQIN_ADSP_ERR_PHDR_BOUNDS;
        if (out) *out = res;
        return (int)res.status;
    }

    LiuqinAdspSegment segs[LIUQIN_ADSP_MAX_SEGMENTS];
    for (uint16_t i = 0u; i < phnum; ++i) {
        const uint8_t *ph = elf + phoff + (size_t)i * LIUQIN_ELF32_PHDR_SIZE;
        segs[i].type   = liuqin_pol_le32(ph + 0u);
        segs[i].offset = (uint64_t)liuqin_pol_le32(ph + 4u);
        /* ph + 8u is p_vaddr; Qualcomm PAS loads at p_paddr (ph + 12u). */
        segs[i].paddr  = (uint64_t)liuqin_pol_le32(ph + 12u);
        segs[i].filesz = (uint64_t)liuqin_pol_le32(ph + 16u);
        segs[i].memsz  = (uint64_t)liuqin_pol_le32(ph + 20u);
        segs[i].flags  = liuqin_pol_le32(ph + 24u);

        if (!split_mdt && segs[i].filesz > 0u) {
            uint64_t file_end = 0u;
            if (liuqin_u64_add_overflow(segs[i].offset, segs[i].filesz, &file_end) ||
                file_end > (uint64_t)elf_len) {
                res.status = LIUQIN_ADSP_ERR_FILE_OFFSET_OOB;
                res.failing_segment = (int32_t)i;
                if (out) *out = res;
                return (int)res.status;
            }
        }
    }

    return liuqin_adsp_validate_segments(segs, (size_t)phnum, region_base, region_size, out);
}

/* ============================================================================
 * 2. SM8475 3-Cluster CPU DVFS & Thermal Mitigation State Machine
 *    4x Kryo Silver (Cortex-A510, cpu0..3, EPSS 0x17d91000)
 *    3x Kryo Gold   (Cortex-A710, cpu4..6, EPSS 0x17d92000)
 *    1x Kryo Prime  (Cortex-X2,   cpu7,    EPSS 0x17d93000)
 * ============================================================================ */

#define LIUQIN_EPSS_DOMAIN0_BASE 0x17D91000ULL
#define LIUQIN_EPSS_DOMAIN1_BASE 0x17D92000ULL
#define LIUQIN_EPSS_DOMAIN2_BASE 0x17D93000ULL

enum {
    LIUQIN_CPU_CLUSTER_SILVER = 0u,
    LIUQIN_CPU_CLUSTER_GOLD   = 1u,
    LIUQIN_CPU_CLUSTER_PRIME  = 2u,
    LIUQIN_CPU_CLUSTER_COUNT  = 3u,
    LIUQIN_CPU_CORE_COUNT     = 8u,
    LIUQIN_CPU_XO_KHZ         = 19200u,

    /* Exact SM8475 EPSS frequency limits (all integer multiples of 19.2 MHz). */
    LIUQIN_SILVER_MIN_KHZ     = 307200u,  /* 16 * 19.2 MHz */
    LIUQIN_SILVER_FLOOR_KHZ   = 768000u,  /* 40 * 19.2 MHz (spinlock-safe floor) */
    LIUQIN_SILVER_MAX_KHZ     = 2016000u, /* 105 * 19.2 MHz */

    LIUQIN_GOLD_MIN_KHZ       = 633600u,  /* 33 * 19.2 MHz */
    LIUQIN_GOLD_MAX_KHZ       = 2745600u, /* 143 * 19.2 MHz */

    LIUQIN_PRIME_MIN_KHZ      = 844800u,  /* 44 * 19.2 MHz */
    LIUQIN_PRIME_MAX_KHZ      = 3187200u, /* 166 * 19.2 MHz */

    /* Boot-first-minute background load throttle duration (ms). */
    LIUQIN_BOOT_THROTTLE_MS   = 60000u,

    /* Sentinel for absent temperature sensor readings. */
    LIUQIN_TEMP_NONE          = (-2147483647 - 1),
};

typedef enum {
    LIUQIN_POWER_MODE_AUTO       = 0u,
    LIUQIN_POWER_MODE_LOW_POWER  = 1u,
    LIUQIN_POWER_MODE_HIGH_POWER = 2u,
} LiuqinPowerMode;

typedef enum {
    LIUQIN_THERMAL_NOMINAL  = 0u,
    LIUQIN_THERMAL_MODERATE = 1u,
    LIUQIN_THERMAL_HEAVY    = 2u,
    LIUQIN_THERMAL_TRAPPING = 3u,
    LIUQIN_THERMAL_CRITICAL = 4u,
} LiuqinThermalLevel;

typedef struct {
    int32_t soc_temp_deci_c;    /* SoC junction temp in 0.1 degC, or LIUQIN_TEMP_NONE */
    int32_t skin_temp_deci_c;   /* quiet_therm / skin temp in 0.1 degC, or LIUQIN_TEMP_NONE */
    int32_t batt_temp_deci_c;   /* battery pack temp in 0.1 degC, or LIUQIN_TEMP_NONE */
    LiuqinPowerMode power_mode;
    uint64_t uptime_ms;         /* monotonic uptime since boot (ms) */
    bool on_ac;
    bool battery_soc_known;
    uint32_t battery_soc_pct;   /* 0..100 */
} LiuqinDvfsInput;

typedef struct {
    LiuqinThermalLevel thermal_level;
    uint32_t eval_count;
} LiuqinDvfsState;

typedef struct {
    LiuqinThermalLevel thermal_level;
    uint32_t cap_khz[LIUQIN_CPU_CLUSTER_COUNT];
    uint32_t chg_ctrl_level;     /* recommended ADSP BATT_CHG_CTRL_LIM (0..15) */
    bool lpm_active;
    bool boot_throttle_active;
    bool low_batt_cap_active;
} LiuqinDvfsDecision;

static inline uint32_t liuqin_dvfs_quantize_khz(uint32_t cluster, uint32_t target_khz)
{
    static const uint32_t kSilverOpp[] = {
        307200u, 499200u, 672000u, 768000u, 960000u, 1113600u,
        1324800u, 1478400u, 1651200u, 1804800u, 1900800u, 2016000u
    };
    static const uint32_t kGoldOpp[] = {
        633600u, 883200u, 1171200u, 1440000u, 1708800u, 1996800u,
        2265600u, 2496000u, 2611200u, 2745600u
    };
    static const uint32_t kPrimeOpp[] = {
        844800u, 1171200u, 1497600u, 1785600u, 2054400u, 2419200u,
        2649600u, 2841600u, 2995200u, 3187200u
    };

    const uint32_t *lut = kSilverOpp;
    size_t n = sizeof(kSilverOpp) / sizeof(kSilverOpp[0]);
    if (cluster == LIUQIN_CPU_CLUSTER_GOLD) {
        lut = kGoldOpp;
        n = sizeof(kGoldOpp) / sizeof(kGoldOpp[0]);
    } else if (cluster == LIUQIN_CPU_CLUSTER_PRIME) {
        lut = kPrimeOpp;
        n = sizeof(kPrimeOpp) / sizeof(kPrimeOpp[0]);
    }

    uint32_t chosen = lut[0];
    for (size_t i = 0u; i < n; ++i) {
        if (lut[i] <= target_khz) {
            chosen = lut[i];
        } else {
            break;
        }
    }
    return chosen;
}

static inline void liuqin_dvfs_init(LiuqinDvfsState *st)
{
    if (!st) {
        return;
    }
    st->thermal_level = LIUQIN_THERMAL_NOMINAL;
    st->eval_count = 0u;
}

static inline bool liuqin_temp_ge(int32_t temp_deci_c, int32_t thresh_deci_c)
{
    return temp_deci_c != LIUQIN_TEMP_NONE && temp_deci_c >= thresh_deci_c;
}

static inline bool liuqin_temp_below_or_none(int32_t temp_deci_c, int32_t clear_deci_c)
{
    return temp_deci_c == LIUQIN_TEMP_NONE || temp_deci_c < clear_deci_c;
}

static inline uint32_t liuqin_min_u32(uint32_t a, uint32_t b)
{
    return a < b ? a : b;
}

static inline void liuqin_dvfs_evaluate(LiuqinDvfsState *st, const LiuqinDvfsInput *in,
                                        LiuqinDvfsDecision *out)
{
    if (!st || !in || !out) {
        return;
    }

    /* Trip points in 0.1 degC with hysteresis:
     *   L1 Moderate: skin>=40.0 / batt>=40.0 / soc>=80.0 (clear <38.0 / <38.0 / <76.0)
     *   L2 Heavy:    skin>=43.0 / batt>=43.0 / soc>=90.0 (clear <41.0 / <41.0 / <85.0)
     *   L3 Trapping: skin>=46.0 / batt>=45.0 / soc>=98.0 (clear <44.0 / <43.0 / <93.0)
     *   L4 Critical: skin>=50.0 / batt>=48.0 / soc>=105.0 (clear <47.0 / <46.0 / <98.0)
     */
    static const int32_t kSkinTrig[4] = { 400, 430, 460, 500 };
    static const int32_t kSkinClr[4]  = { 380, 410, 440, 470 };
    static const int32_t kBattTrig[4] = { 400, 430, 450, 480 };
    static const int32_t kBattClr[4]  = { 380, 410, 430, 460 };
    static const int32_t kSocTrig[4]  = { 800, 900, 980, 1050 };
    static const int32_t kSocClr[4]   = { 760, 850, 930, 980 };

    uint32_t level = (uint32_t)st->thermal_level;

    /* Escalate immediately to the highest breached trip point. */
    for (uint32_t t = 4u; t >= 1u; --t) {
        const uint32_t idx = t - 1u;
        if (liuqin_temp_ge(in->skin_temp_deci_c, kSkinTrig[idx]) ||
            liuqin_temp_ge(in->batt_temp_deci_c, kBattTrig[idx]) ||
            liuqin_temp_ge(in->soc_temp_deci_c, kSocTrig[idx])) {
            if (t > level) {
                level = t;
            }
            break;
        }
    }

    /* De-escalate only once ALL sensors are strictly below the hysteresis clear threshold. */
    while (level > 0u) {
        const uint32_t idx = level - 1u;
        if (liuqin_temp_below_or_none(in->skin_temp_deci_c, kSkinClr[idx]) &&
            liuqin_temp_below_or_none(in->batt_temp_deci_c, kBattClr[idx]) &&
            liuqin_temp_below_or_none(in->soc_temp_deci_c, kSocClr[idx])) {
            level--;
        } else {
            break;
        }
    }

    st->thermal_level = (LiuqinThermalLevel)level;
    st->eval_count++;

    /* Base per-cluster caps from thermal mitigation level (exact SM8475 OPPs). */
    static const uint32_t kThermalCaps[5][LIUQIN_CPU_CLUSTER_COUNT] = {
        /* NOMINAL  */ { LIUQIN_SILVER_MAX_KHZ, LIUQIN_GOLD_MAX_KHZ, LIUQIN_PRIME_MAX_KHZ },
        /* MODERATE */ { 1804800u,              2496000u,            2649600u             },
        /* HEAVY    */ { 1478400u,              1996800u,            2054400u             },
        /* TRAPPING */ { 1113600u,              1440000u,            1497600u             },
        /* CRITICAL */ { LIUQIN_SILVER_FLOOR_KHZ, 883200u,           1171200u             },
    };
    static const uint32_t kChgCtrlLevel[5] = { 0u, 5u, 10u, 13u, 15u };

    uint32_t caps[LIUQIN_CPU_CLUSTER_COUNT];
    for (uint32_t c = 0u; c < LIUQIN_CPU_CLUSTER_COUNT; ++c) {
        caps[c] = kThermalCaps[level][c];
    }

    /* Low Power Mode caps (overrides AUTO/HIGH_POWER thermal ceiling downward only). */
    const bool lpm = (in->power_mode == LIUQIN_POWER_MODE_LOW_POWER);
    if (lpm) {
        caps[LIUQIN_CPU_CLUSTER_SILVER] = liuqin_min_u32(caps[LIUQIN_CPU_CLUSTER_SILVER], 1651200u);
        caps[LIUQIN_CPU_CLUSTER_GOLD]   = liuqin_min_u32(caps[LIUQIN_CPU_CLUSTER_GOLD],   1996800u);
        caps[LIUQIN_CPU_CLUSTER_PRIME]  = liuqin_min_u32(caps[LIUQIN_CPU_CLUSTER_PRIME],  2054400u);
    }

    /* Boot-first-minute background load throttle (first 60 s after kernel boot). */
    const bool boot_throttle = (in->uptime_ms < (uint64_t)LIUQIN_BOOT_THROTTLE_MS);
    if (boot_throttle) {
        caps[LIUQIN_CPU_CLUSTER_SILVER] = liuqin_min_u32(caps[LIUQIN_CPU_CLUSTER_SILVER], 1804800u);
        caps[LIUQIN_CPU_CLUSTER_GOLD]   = liuqin_min_u32(caps[LIUQIN_CPU_CLUSTER_GOLD],   2265600u);
        caps[LIUQIN_CPU_CLUSTER_PRIME]  = liuqin_min_u32(caps[LIUQIN_CPU_CLUSTER_PRIME],  2419200u);
    }

    /* Low-battery emergency cap on battery <= 5% SoC to avoid voltage brownout. */
    const bool low_batt = (!in->on_ac && in->battery_soc_known && in->battery_soc_pct <= 5u);
    if (low_batt) {
        caps[LIUQIN_CPU_CLUSTER_SILVER] = liuqin_min_u32(caps[LIUQIN_CPU_CLUSTER_SILVER], 1324800u);
        caps[LIUQIN_CPU_CLUSTER_GOLD]   = liuqin_min_u32(caps[LIUQIN_CPU_CLUSTER_GOLD],   1440000u);
        caps[LIUQIN_CPU_CLUSTER_PRIME]  = liuqin_min_u32(caps[LIUQIN_CPU_CLUSTER_PRIME],  1497600u);
    }

    /* Preserve XNU spinlock-safe Silver floor and quantize every cluster to SM8475 LUT. */
    if (caps[LIUQIN_CPU_CLUSTER_SILVER] < LIUQIN_SILVER_FLOOR_KHZ) {
        caps[LIUQIN_CPU_CLUSTER_SILVER] = LIUQIN_SILVER_FLOOR_KHZ;
    }

    out->thermal_level = st->thermal_level;
    for (uint32_t c = 0u; c < LIUQIN_CPU_CLUSTER_COUNT; ++c) {
        out->cap_khz[c] = liuqin_dvfs_quantize_khz(c, caps[c]);
    }
    out->chg_ctrl_level = kChgCtrlLevel[level];
    out->lpm_active = lpm;
    out->boot_throttle_active = boot_throttle;
    out->low_batt_cap_active = low_batt;
}

/* ============================================================================
 * 3. platform-sleep=1 Suspend/Resume Sequencer, Wake-Source Arbitration,
 *    and ARM PSCI 1.0 power_state / SYSTEM_SUSPEND Encoding
 * ============================================================================ */

/* Hardware wake-line bindings verified from sm8475-xiaomi-liuqin.dts & LiuqinButtons.cpp. */
enum {
    LIUQIN_WAKE_GPIO_HALL_LID    = 10u,    /* TLMM GPIO 10, active low (0=closed, 1=open) */
    LIUQIN_WAKE_GPIO_HALL_TABLET = 23u,    /* TLMM GPIO 23, active high */
    LIUQIN_WAKE_GPIO_KEYBOARD    = 46u,    /* WN8030 wake IRQ */
    LIUQIN_WAKE_GPIO_WOWLAN      = 96u,    /* WCN6855 PCIe0 WAKE#, active high */
    LIUQIN_WAKE_TLMM_SPI         = 208u,   /* GIC INTID 240 */
    LIUQIN_WAKE_SPMI_SPI         = 481u,   /* PDC pin 1 -> GIC INTID 513 */
    LIUQIN_WAKE_PON_PPID         = 0x013u, /* PMK8350 PON */
    LIUQIN_WAKE_PON_POWER_BIT    = 0x80u,

    /* TLMM INTR_CFG bits. */
    LIUQIN_TLMM_INTR_ENABLE      = (1u << 0),
    LIUQIN_TLMM_INTR_POLARITY    = (1u << 1),
    LIUQIN_TLMM_INTR_DETECT_MASK = (3u << 2),
};

/* Wake-source bitmask (ordered by arbitration priority). */
enum {
    LIUQIN_WAKE_NONE         = 0u,
    LIUQIN_WAKE_POWER_KEY    = (1u << 0),
    LIUQIN_WAKE_HALL_LID     = (1u << 1),
    LIUQIN_WAKE_USBC_VBUS    = (1u << 2),
    LIUQIN_WAKE_WOWLAN       = (1u << 3),
    LIUQIN_WAKE_KEYBOARD     = (1u << 4),
    LIUQIN_WAKE_RTC_TIMER    = (1u << 5),
    LIUQIN_WAKE_VALID_MASK   = (LIUQIN_WAKE_POWER_KEY | LIUQIN_WAKE_HALL_LID |
                                LIUQIN_WAKE_USBC_VBUS | LIUQIN_WAKE_WOWLAN |
                                LIUQIN_WAKE_KEYBOARD  | LIUQIN_WAKE_RTC_TIMER),
    LIUQIN_WAKE_DEFAULT_MASK = (LIUQIN_WAKE_POWER_KEY | LIUQIN_WAKE_HALL_LID |
                                LIUQIN_WAKE_USBC_VBUS | LIUQIN_WAKE_WOWLAN),
};

/* Active subsystem inhibit locks blocking deep sleep entry. */
enum {
    LIUQIN_SLEEP_INHIBIT_NONE          = 0u,
    LIUQIN_SLEEP_INHIBIT_DMA           = (1u << 0),
    LIUQIN_SLEEP_INHIBIT_USB           = (1u << 1),
    LIUQIN_SLEEP_INHIBIT_DISPLAY       = (1u << 2),
    LIUQIN_SLEEP_INHIBIT_AUDIO         = (1u << 3),
    LIUQIN_SLEEP_INHIBIT_CHARGING_AUTH = (1u << 4),
    LIUQIN_SLEEP_INHIBIT_ALL_MASK      = (LIUQIN_SLEEP_INHIBIT_DMA |
                                          LIUQIN_SLEEP_INHIBIT_USB |
                                          LIUQIN_SLEEP_INHIBIT_DISPLAY |
                                          LIUQIN_SLEEP_INHIBIT_AUDIO |
                                          LIUQIN_SLEEP_INHIBIT_CHARGING_AUTH),
};

/* ARM PSCI 1.0 SMC64/SMC32 function IDs & SM8475 DTS idle power_state encodings. */
#define LIUQIN_PSCI_VERSION            0x84000000u
#define LIUQIN_PSCI_CPU_SUSPEND_64     0xC4000001u
#define LIUQIN_PSCI_CPU_OFF            0x84000002u
#define LIUQIN_PSCI_CPU_ON_64          0xC4000003u
#define LIUQIN_PSCI_SYSTEM_OFF         0x84000008u
#define LIUQIN_PSCI_SYSTEM_RESET       0x84000009u
#define LIUQIN_PSCI_FEATURES           0x8400000Au
#define LIUQIN_PSCI_SYSTEM_SUSPEND_64  0xC400000Eu

/* ARM PSCI 1.0 Extended StateID bitfields (DEN0022D Section 5.4.2). */
#define LIUQIN_PSCI_EXT_STATE_ID_MASK  0x00FFFFFFu
#define LIUQIN_PSCI_EXT_PWR_LVL_SHIFT  24u
#define LIUQIN_PSCI_EXT_PWR_LVL_MASK   (0x3u << 24)
#define LIUQIN_PSCI_EXT_STATE_TYPE_PD  (1u << 30)
#define LIUQIN_PSCI_EXT_RESERVED_MASK  0xBC000000u /* bits [31] and [29:26] must be 0 */

/* SM8475 / SM8450 DTS-verified PSCI suspend parameters (sm8450.dtsi). */
#define LIUQIN_PSCI_STATE_WFI_RET      0x00000000u /* retention / standby */
#define LIUQIN_PSCI_STATE_CPU_PC       0x40000004u /* silver/gold rail power-collapse */
#define LIUQIN_PSCI_STATE_CLUSTER_PC0  0x41000044u /* cluster-sleep-0 */
#define LIUQIN_PSCI_STATE_CLUSTER_PC1  0x4100C344u /* cluster-sleep-1 (AOSS/CX collapse) */

typedef enum {
    LIUQIN_SLEEP_AWAKE     = 0u,
    LIUQIN_SLEEP_QUIESCING = 1u,
    LIUQIN_SLEEP_SUSPENDED = 2u,
    LIUQIN_SLEEP_RESUMING  = 3u,
} LiuqinSleepState;

typedef enum {
    LIUQIN_SLEEP_ALLOW                = 0,
    LIUQIN_SLEEP_REJECT_NULL          = -1,
    LIUQIN_SLEEP_REJECT_DISABLED      = -2, /* platform-sleep=1 not set */
    LIUQIN_SLEEP_REJECT_BAD_STATE     = -3,
    LIUQIN_SLEEP_REJECT_INHIBITED     = -4, /* active DMA/USB/display/audio lock */
    LIUQIN_SLEEP_REJECT_NO_WAKE_SRC   = -5, /* zero wake sources armed */
    LIUQIN_SLEEP_REJECT_CPUS_ONLINE   = -6, /* secondary cores not parked for SYSTEM_SUSPEND */
    LIUQIN_SLEEP_REJECT_BAD_ENTRY     = -7, /* unaligned or null physical resume entry */
    LIUQIN_SLEEP_REJECT_BAD_PSCI      = -8, /* invalid PSCI power_state encoding */
} LiuqinSleepRejectReason;

typedef struct {
    LiuqinSleepState state;
    bool platform_sleep_enabled;
    uint32_t inhibit_mask;
    uint32_t armed_wake_mask;
    uint32_t active_sleep_wake_mask; /* effective wake sources for current sleep cycle */
    bool lid_closed_on_entry;
    bool swallow_power_key;
    uint32_t last_wake_source;
    uint32_t last_psci_fn;
    uint32_t last_psci_power_state;
    uint32_t sleep_count;
    uint32_t wake_count;
    uint32_t reject_count;
} LiuqinSleepSequencer;

static inline bool liuqin_psci_encode_power_state(uint32_t state_id, uint32_t power_level,
                                                  bool powerdown, uint32_t *out_state)
{
    if (!out_state) {
        return false;
    }
    if (state_id > LIUQIN_PSCI_EXT_STATE_ID_MASK || power_level > 2u) {
        return false;
    }
    if (powerdown && state_id == 0u) {
        return false;
    }
    uint32_t v = state_id | (power_level << LIUQIN_PSCI_EXT_PWR_LVL_SHIFT);
    if (powerdown) {
        v |= LIUQIN_PSCI_EXT_STATE_TYPE_PD;
    }
    *out_state = v;
    return true;
}

static inline bool liuqin_psci_validate_power_state(uint32_t power_state)
{
    if ((power_state & LIUQIN_PSCI_EXT_RESERVED_MASK) != 0u) {
        return false;
    }
    const uint32_t pwr_lvl = (power_state & LIUQIN_PSCI_EXT_PWR_LVL_MASK) >> LIUQIN_PSCI_EXT_PWR_LVL_SHIFT;
    if (pwr_lvl > 2u) {
        return false;
    }
    const bool pd = (power_state & LIUQIN_PSCI_EXT_STATE_TYPE_PD) != 0u;
    const uint32_t state_id = power_state & LIUQIN_PSCI_EXT_STATE_ID_MASK;
    if (pd && state_id == 0u) {
        return false;
    }
    return true;
}

static inline bool liuqin_psci_validate_system_suspend(uint32_t smc_id, uint64_t entry_paddr,
                                                       uint32_t secondary_online_mask)
{
    if (smc_id != LIUQIN_PSCI_SYSTEM_SUSPEND_64) {
        return false;
    }
    if (entry_paddr == 0u || (entry_paddr & 0xFFFULL) != 0u) {
        return false;
    }
    if (secondary_online_mask != 0u) {
        return false;
    }
    return true;
}

static inline uint32_t liuqin_sleep_lid_intr_cfg(uint32_t saved_cfg, bool lid_closed, bool wake_on_lid)
{
    if (!wake_on_lid) {
        return saved_cfg & ~LIUQIN_TLMM_INTR_ENABLE;
    }
    if (!lid_closed) {
        /* Lid already open at sleep entry: do not arm level-high wake (would wake immediately). */
        return saved_cfg & ~LIUQIN_TLMM_INTR_ENABLE;
    }
    /* Lid closed (pin low): arm level-high interrupt so opening the lid wakes immediately. */
    return (saved_cfg & ~LIUQIN_TLMM_INTR_DETECT_MASK) |
           LIUQIN_TLMM_INTR_POLARITY | LIUQIN_TLMM_INTR_ENABLE;
}

static inline void liuqin_sleep_init(LiuqinSleepSequencer *seq, bool platform_sleep_enabled)
{
    if (!seq) {
        return;
    }
    seq->state = LIUQIN_SLEEP_AWAKE;
    seq->platform_sleep_enabled = platform_sleep_enabled;
    seq->inhibit_mask = LIUQIN_SLEEP_INHIBIT_NONE;
    seq->armed_wake_mask = LIUQIN_WAKE_DEFAULT_MASK;
    seq->active_sleep_wake_mask = LIUQIN_WAKE_NONE;
    seq->lid_closed_on_entry = false;
    seq->swallow_power_key = false;
    seq->last_wake_source = LIUQIN_WAKE_NONE;
    seq->last_psci_fn = 0u;
    seq->last_psci_power_state = 0u;
    seq->sleep_count = 0u;
    seq->wake_count = 0u;
    seq->reject_count = 0u;
}

static inline void liuqin_sleep_inhibit_acquire(LiuqinSleepSequencer *seq, uint32_t mask)
{
    if (!seq) {
        return;
    }
    seq->inhibit_mask |= (mask & LIUQIN_SLEEP_INHIBIT_ALL_MASK);
}

static inline void liuqin_sleep_inhibit_release(LiuqinSleepSequencer *seq, uint32_t mask)
{
    if (!seq) {
        return;
    }
    seq->inhibit_mask &= ~(mask & LIUQIN_SLEEP_INHIBIT_ALL_MASK);
}

static inline void liuqin_sleep_set_wake_sources(LiuqinSleepSequencer *seq, uint32_t mask)
{
    if (!seq) {
        return;
    }
    seq->armed_wake_mask = (mask & LIUQIN_WAKE_VALID_MASK);
}

static inline LiuqinSleepRejectReason liuqin_sleep_can_enter(const LiuqinSleepSequencer *seq,
                                                             bool deep_system_suspend,
                                                             uint32_t secondary_online_mask,
                                                             uint64_t resume_entry_paddr)
{
    if (!seq) {
        return LIUQIN_SLEEP_REJECT_NULL;
    }
    if (!seq->platform_sleep_enabled) {
        return LIUQIN_SLEEP_REJECT_DISABLED;
    }
    if (seq->state != LIUQIN_SLEEP_AWAKE) {
        return LIUQIN_SLEEP_REJECT_BAD_STATE;
    }
    if (seq->inhibit_mask != LIUQIN_SLEEP_INHIBIT_NONE) {
        return LIUQIN_SLEEP_REJECT_INHIBITED;
    }
    if ((seq->armed_wake_mask & LIUQIN_WAKE_VALID_MASK) == LIUQIN_WAKE_NONE) {
        return LIUQIN_SLEEP_REJECT_NO_WAKE_SRC;
    }
    if (deep_system_suspend) {
        if (secondary_online_mask != 0u) {
            return LIUQIN_SLEEP_REJECT_CPUS_ONLINE;
        }
        if (resume_entry_paddr == 0u || (resume_entry_paddr & 0xFFFULL) != 0u) {
            return LIUQIN_SLEEP_REJECT_BAD_ENTRY;
        }
    }
    return LIUQIN_SLEEP_ALLOW;
}

static inline LiuqinSleepRejectReason liuqin_sleep_begin(LiuqinSleepSequencer *seq,
                                                         bool deep_system_suspend,
                                                         bool lid_closed,
                                                         uint32_t secondary_online_mask,
                                                         uint64_t resume_entry_paddr,
                                                         uint32_t *out_psci_fn,
                                                         uint32_t *out_psci_power_state)
{
    LiuqinSleepRejectReason rc = liuqin_sleep_can_enter(seq, deep_system_suspend,
                                                        secondary_online_mask, resume_entry_paddr);
    if (rc != LIUQIN_SLEEP_ALLOW) {
        if (seq) {
            seq->reject_count++;
        }
        return rc;
    }

    /* Effective wake mask: Hall Lid only wakes when lid was closed on sleep entry. */
    uint32_t eff_wake = seq->armed_wake_mask & LIUQIN_WAKE_VALID_MASK;
    if (!lid_closed) {
        eff_wake &= ~LIUQIN_WAKE_HALL_LID;
    }
    if (eff_wake == LIUQIN_WAKE_NONE) {
        seq->reject_count++;
        return LIUQIN_SLEEP_REJECT_NO_WAKE_SRC;
    }

    uint32_t psci_fn = deep_system_suspend ? LIUQIN_PSCI_SYSTEM_SUSPEND_64
                                           : LIUQIN_PSCI_CPU_SUSPEND_64;
    uint32_t psci_state = LIUQIN_PSCI_STATE_CLUSTER_PC1;
    if (!liuqin_psci_validate_power_state(psci_state)) {
        seq->reject_count++;
        return LIUQIN_SLEEP_REJECT_BAD_PSCI;
    }
    if (deep_system_suspend &&
        !liuqin_psci_validate_system_suspend(psci_fn, resume_entry_paddr, secondary_online_mask)) {
        seq->reject_count++;
        return LIUQIN_SLEEP_REJECT_BAD_ENTRY;
    }

    seq->state = LIUQIN_SLEEP_QUIESCING;
    seq->lid_closed_on_entry = lid_closed;
    seq->active_sleep_wake_mask = eff_wake;
    seq->last_psci_fn = psci_fn;
    seq->last_psci_power_state = psci_state;
    seq->state = LIUQIN_SLEEP_SUSPENDED;
    seq->sleep_count++;

    if (out_psci_fn) *out_psci_fn = psci_fn;
    if (out_psci_power_state) *out_psci_power_state = psci_state;
    return LIUQIN_SLEEP_ALLOW;
}

static inline void liuqin_sleep_abort(LiuqinSleepSequencer *seq)
{
    if (!seq) {
        return;
    }
    if (seq->state == LIUQIN_SLEEP_QUIESCING || seq->state == LIUQIN_SLEEP_SUSPENDED) {
        seq->state = LIUQIN_SLEEP_AWAKE;
        seq->active_sleep_wake_mask = LIUQIN_WAKE_NONE;
    }
}

static inline uint32_t liuqin_sleep_arbitrate_wake(uint32_t armed_mask, uint32_t raw_wake_mask)
{
    const uint32_t eligible = armed_mask & raw_wake_mask & LIUQIN_WAKE_VALID_MASK;
    static const uint32_t kPriority[] = {
        LIUQIN_WAKE_POWER_KEY,
        LIUQIN_WAKE_HALL_LID,
        LIUQIN_WAKE_USBC_VBUS,
        LIUQIN_WAKE_WOWLAN,
        LIUQIN_WAKE_KEYBOARD,
        LIUQIN_WAKE_RTC_TIMER,
    };
    for (size_t i = 0u; i < sizeof(kPriority) / sizeof(kPriority[0]); ++i) {
        if ((eligible & kPriority[i]) != 0u) {
            return kPriority[i];
        }
    }
    return LIUQIN_WAKE_NONE;
}

static inline bool liuqin_sleep_handle_wake(LiuqinSleepSequencer *seq, uint32_t raw_wake_mask,
                                            uint32_t *out_primary_wake)
{
    if (out_primary_wake) {
        *out_primary_wake = LIUQIN_WAKE_NONE;
    }
    if (!seq || seq->state != LIUQIN_SLEEP_SUSPENDED) {
        return false;
    }

    const uint32_t primary = liuqin_sleep_arbitrate_wake(seq->active_sleep_wake_mask, raw_wake_mask);
    if (primary == LIUQIN_WAKE_NONE) {
        return false;
    }

    seq->state = LIUQIN_SLEEP_RESUMING;
    seq->last_wake_source = primary;
    seq->swallow_power_key = (primary == LIUQIN_WAKE_POWER_KEY);
    seq->active_sleep_wake_mask = LIUQIN_WAKE_NONE;
    seq->state = LIUQIN_SLEEP_AWAKE;
    seq->wake_count++;

    if (out_primary_wake) {
        *out_primary_wake = primary;
    }
    return true;
}

static inline bool liuqin_sleep_swallow_power_key(LiuqinSleepSequencer *seq, bool pressed)
{
    if (!seq || !seq->swallow_power_key) {
        return pressed;
    }
    if (!pressed) {
        seq->swallow_power_key = false;
    }
    return false;
}

#ifdef __cplusplus
}
#endif

#endif /* LIUQIN_POWER_POLICY_H */
