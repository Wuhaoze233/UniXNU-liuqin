/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "QcomSmem.h"

#include <string.h>

static uint16_t rd_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void wr_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void wr_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static bool add_u64_ovf(uint64_t a, uint64_t b, uint64_t *out)
{
    if (b > UINT64_MAX - a) return true;
    *out = a + b;
    return false;
}

static bool align_up_u64(uint64_t val, uint64_t align, uint64_t *out)
{
    if (align == 0u || (align & (align - 1u)) != 0u) return false;
    uint64_t sum = 0u;
    if (add_u64_ovf(val, align - 1u, &sum)) return false;
    *out = sum & ~(align - 1u);
    return true;
}

static bool spans_overlap(const uint8_t *a, size_t a_len, const uint8_t *b, size_t b_len)
{
    const uintptr_t a0 = (uintptr_t)a;
    const uintptr_t b0 = (uintptr_t)b;
    const uintptr_t a1 = a0 + a_len;
    const uintptr_t b1 = b0 + b_len;
    return (a0 < b1) && (b0 < a1);
}

int qcom_smem_init(QcomSmemRegion *smem, void *virt_base, size_t size, uint64_t phys_base)
{
    if (!smem || !virt_base) return QCOM_SMEM_ERR_NULL;
    memset(smem, 0, sizeof(*smem));

    if (size < QCOM_SMEM_MIN_REGION_SIZE || (size & 0xFFFu) != 0u) {
        return QCOM_SMEM_ERR_TOO_SMALL;
    }

    uint8_t *base = (uint8_t *)virt_base;

    /* 1. Validate SBL primary SMEM header (drivers/soc/qcom/smem.c:1181-1224). */
    const uint32_t initialized = rd_le32(base + QCOM_SMEM_HDR_INITIALIZED_OFF);
    const uint32_t reserved = rd_le32(base + QCOM_SMEM_HDR_RESERVED_OFF);
    if (initialized != 1u || reserved != 0u) {
        return QCOM_SMEM_ERR_NOT_INITIALIZED;
    }

    const uint32_t sbl_ver = rd_le32(base + QCOM_SMEM_HDR_VERSION_OFF +
                                     (QCOM_SMEM_MASTER_SBL_VERSION_INDEX * 4u));
    if ((sbl_ver >> 16) != QCOM_SMEM_GLOBAL_PART_VERSION) {
        return QCOM_SMEM_ERR_BAD_VERSION;
    }

    /* 2. Validate $TOC partition table located in the last 4 KiB of the SMEM region. */
    const uint8_t *ptable = base + (size - QCOM_SMEM_PTABLE_SIZE);
    if (rd_le32(ptable + 0u) != QCOM_SMEM_PTABLE_MAGIC_LE) {
        return QCOM_SMEM_ERR_BAD_PTABLE;
    }
    if (rd_le32(ptable + 4u) != QCOM_SMEM_PTABLE_VERSION) {
        return QCOM_SMEM_ERR_BAD_PTABLE;
    }

    const uint32_t num_entries = rd_le32(ptable + 8u);
    const uint64_t entries_bytes = (uint64_t)num_entries * QCOM_SMEM_PTABLE_ENTRY_BYTES;
    uint64_t ptable_end = 0u;
    if (add_u64_ovf(QCOM_SMEM_PTABLE_HDR_BYTES, entries_bytes, &ptable_end) ||
        ptable_end > QCOM_SMEM_PTABLE_SIZE) {
        return QCOM_SMEM_ERR_BAD_PTABLE;
    }

    /* 3. Parse optional SIII smem_info block immediately following the TOC entries. */
    uint32_t item_count = QCOM_SMEM_DEFAULT_ITEM_COUNT;
    if (ptable_end + QCOM_SMEM_INFO_BYTES <= QCOM_SMEM_PTABLE_SIZE) {
        const uint8_t *info = ptable + (size_t)ptable_end;
        if (rd_le32(info + 0u) == QCOM_SMEM_INFO_MAGIC_LE) {
            const uint16_t n = rd_le16(info + 16u);
            if (n == 0u) return QCOM_SMEM_ERR_BAD_PTABLE;
            item_count = (uint32_t)n;
        }
    }

    smem->base = base;
    smem->size = size;
    smem->phys_base = phys_base ? phys_base : QCOM_SMEM_SM8475_PHYS_BASE;
    smem->sbl_version = sbl_ver;
    smem->item_count = item_count;
    smem->num_partitions = num_entries;
    smem->initialized = true;
    return QCOM_SMEM_OK;
}

static int validate_partition_header(
    const QcomSmemRegion *smem,
    uint32_t offset,
    uint32_t part_size,
    uint16_t host0,
    uint16_t host1,
    uint32_t cacheline,
    QcomSmemPartition *out_part
)
{
    if (offset == 0u || part_size < QCOM_SMEM_PART_HDR_BYTES) {
        return QCOM_SMEM_ERR_BAD_PARTITION;
    }

    /* Partitions must stay strictly inside [0, smem->size - QCOM_SMEM_PTABLE_SIZE]. */
    uint64_t end = 0u;
    if (add_u64_ovf((uint64_t)offset, (uint64_t)part_size, &end) ||
        end > (uint64_t)(smem->size - QCOM_SMEM_PTABLE_SIZE)) {
        return QCOM_SMEM_ERR_OVERFLOW;
    }

    uint8_t *pbase = smem->base + offset;
    if (rd_le32(pbase + 0u) != QCOM_SMEM_PART_MAGIC_LE) {
        return QCOM_SMEM_ERR_BAD_PARTITION;
    }
    if (rd_le16(pbase + 4u) != host0 || rd_le16(pbase + 6u) != host1) {
        return QCOM_SMEM_ERR_BAD_PARTITION;
    }
    if (rd_le32(pbase + 8u) != part_size) {
        return QCOM_SMEM_ERR_BAD_PARTITION;
    }

    const uint32_t free_uncached = rd_le32(pbase + 12u);
    const uint32_t free_cached = rd_le32(pbase + 16u);
    if (free_uncached < QCOM_SMEM_PART_HDR_BYTES ||
        free_uncached > part_size ||
        free_cached > part_size ||
        free_uncached > free_cached) {
        return QCOM_SMEM_ERR_BAD_PARTITION;
    }

    if (cacheline != 0u && ((cacheline & (cacheline - 1u)) != 0u || cacheline > 4096u)) {
        return QCOM_SMEM_ERR_BAD_PARTITION;
    }

    out_part->base = pbase;
    out_part->size = (size_t)part_size;
    out_part->offset_in_smem = offset;
    out_part->cacheline = cacheline ? cacheline : 8u;
    out_part->host0 = host0;
    out_part->host1 = host1;
    return QCOM_SMEM_OK;
}

int qcom_smem_find_partition(
    const QcomSmemRegion *smem,
    uint16_t local_host,
    uint16_t remote_host,
    QcomSmemPartition *out_part
)
{
    if (!smem || !out_part) return QCOM_SMEM_ERR_NULL;
    if (!smem->initialized || !smem->base) return QCOM_SMEM_ERR_NOT_INITIALIZED;

    memset(out_part, 0, sizeof(*out_part));

    const uint8_t *ptable = smem->base + (smem->size - QCOM_SMEM_PTABLE_SIZE);
    for (uint32_t i = 0u; i < smem->num_partitions; ++i) {
        const uint8_t *e = ptable + QCOM_SMEM_PTABLE_HDR_BYTES +
                           ((size_t)i * QCOM_SMEM_PTABLE_ENTRY_BYTES);
        const uint32_t offset = rd_le32(e + 0u);
        const uint32_t psize = rd_le32(e + 4u);
        const uint16_t h0 = rd_le16(e + 12u);
        const uint16_t h1 = rd_le16(e + 14u);
        const uint32_t cacheline = rd_le32(e + 16u);

        if (offset == 0u || psize == 0u) continue;

        const bool match_fwd = (h0 == local_host && h1 == remote_host);
        const bool match_rev = (h0 == remote_host && h1 == local_host);
        if (!match_fwd && !match_rev) continue;

        return validate_partition_header(smem, offset, psize, h0, h1, cacheline, out_part);
    }

    return QCOM_SMEM_ERR_NOT_FOUND;
}

int qcom_smem_partition_get_item(
    const QcomSmemPartition *part,
    uint16_t item_id,
    QcomSmemItem *out_item
)
{
    if (!part || !part->base || !out_item) return QCOM_SMEM_ERR_NULL;
    if (part->size < QCOM_SMEM_PART_HDR_BYTES) return QCOM_SMEM_ERR_BAD_PARTITION;

    memset(out_item, 0, sizeof(*out_item));

    if (rd_le32(part->base + 0u) != QCOM_SMEM_PART_MAGIC_LE) {
        return QCOM_SMEM_ERR_BAD_PARTITION;
    }

    const uint32_t hdr_size = rd_le32(part->base + 8u);
    const uint32_t free_uncached = rd_le32(part->base + 12u);
    const uint32_t free_cached = rd_le32(part->base + 16u);
    if ((size_t)hdr_size != part->size ||
        free_uncached < QCOM_SMEM_PART_HDR_BYTES ||
        free_uncached > hdr_size ||
        free_cached > hdr_size ||
        free_uncached > free_cached) {
        return QCOM_SMEM_ERR_BAD_PARTITION;
    }

    /* 1. Walk uncached entries forward: [QCOM_SMEM_PART_HDR_BYTES, free_uncached). */
    uint64_t off = QCOM_SMEM_PART_HDR_BYTES;
    while (off < (uint64_t)free_uncached) {
        if ((uint64_t)free_uncached - off < QCOM_SMEM_PRIV_ENTRY_BYTES) {
            return QCOM_SMEM_ERR_BAD_PARTITION;
        }

        const uint8_t *e = part->base + (size_t)off;
        const uint16_t canary = rd_le16(e + 0u);
        if (canary != QCOM_SMEM_PRIVATE_CANARY) {
            return QCOM_SMEM_ERR_BAD_CANARY;
        }

        const uint16_t e_item = rd_le16(e + 2u);
        const uint32_t e_size = rd_le32(e + 4u);
        const uint16_t pad_data = rd_le16(e + 8u);
        const uint16_t pad_hdr = rd_le16(e + 10u);

        if ((uint32_t)pad_data > e_size) {
            return QCOM_SMEM_ERR_BAD_PARTITION;
        }

        uint64_t data_off = 0u;
        uint64_t next_off = 0u;
        if (add_u64_ovf(off, (uint64_t)QCOM_SMEM_PRIV_ENTRY_BYTES + (uint64_t)pad_hdr, &data_off) ||
            add_u64_ovf(data_off, (uint64_t)e_size, &next_off) ||
            next_off > (uint64_t)free_uncached ||
            next_off <= off) {
            return QCOM_SMEM_ERR_OVERFLOW;
        }

        if (e_item == item_id) {
            out_item->data = part->base + (size_t)data_off;
            out_item->size = (size_t)(e_size - (uint32_t)pad_data);
            out_item->offset_in_partition = (uint32_t)data_off;
            out_item->item_id = e_item;
            out_item->cached = false;
            return QCOM_SMEM_OK;
        }

        off = next_off;
    }

    /* 2. Walk cached entries backward from the tail of the partition. */
    if (free_cached < hdr_size) {
        const uint64_t cl = part->cacheline ? (uint64_t)part->cacheline : 8u;
        uint64_t hdr_stride = 0u;
        if (!align_up_u64(QCOM_SMEM_PRIV_ENTRY_BYTES, cl, &hdr_stride) ||
            hdr_stride > (uint64_t)hdr_size) {
            return QCOM_SMEM_ERR_BAD_PARTITION;
        }

        uint64_t coff = (uint64_t)hdr_size - hdr_stride;
        while (coff > (uint64_t)free_cached) {
            if (coff + QCOM_SMEM_PRIV_ENTRY_BYTES > (uint64_t)hdr_size) {
                return QCOM_SMEM_ERR_OVERFLOW;
            }

            const uint8_t *e = part->base + (size_t)coff;
            const uint16_t canary = rd_le16(e + 0u);
            if (canary != QCOM_SMEM_PRIVATE_CANARY) {
                return QCOM_SMEM_ERR_BAD_CANARY;
            }

            const uint16_t e_item = rd_le16(e + 2u);
            const uint32_t e_size = rd_le32(e + 4u);
            const uint16_t pad_data = rd_le16(e + 8u);

            if ((uint32_t)pad_data > e_size || (uint64_t)e_size > coff) {
                return QCOM_SMEM_ERR_OVERFLOW;
            }

            const uint64_t data_off = coff - (uint64_t)e_size;
            if (data_off < (uint64_t)free_cached || data_off < QCOM_SMEM_PART_HDR_BYTES) {
                return QCOM_SMEM_ERR_OVERFLOW;
            }

            if (e_item == item_id) {
                out_item->data = part->base + (size_t)data_off;
                out_item->size = (size_t)(e_size - (uint32_t)pad_data);
                out_item->offset_in_partition = (uint32_t)data_off;
                out_item->item_id = e_item;
                out_item->cached = true;
                return QCOM_SMEM_OK;
            }

            if (data_off < hdr_stride) break;
            const uint64_t next_coff = data_off - hdr_stride;
            if (next_coff >= coff) return QCOM_SMEM_ERR_OVERFLOW;
            coff = next_coff;
        }
    }

    return QCOM_SMEM_ERR_NOT_FOUND;
}

int qcom_smem_get_item(
    const QcomSmemRegion *smem,
    uint16_t local_host,
    uint16_t remote_host,
    uint16_t item_id,
    QcomSmemItem *out_item
)
{
    if (!smem || !out_item) return QCOM_SMEM_ERR_NULL;
    if (!smem->initialized) return QCOM_SMEM_ERR_NOT_INITIALIZED;
    if ((uint32_t)item_id >= smem->item_count) return QCOM_SMEM_ERR_BAD_ARG;

    QcomSmemPartition part;
    int rc = QCOM_SMEM_ERR_NOT_FOUND;

    if (remote_host != QCOM_SMEM_HOST_ANY && remote_host != QCOM_SMEM_HOST_GLOBAL) {
        rc = qcom_smem_find_partition(smem, local_host, remote_host, &part);
        if (rc == QCOM_SMEM_OK) {
            return qcom_smem_partition_get_item(&part, item_id, out_item);
        }
        if (rc != QCOM_SMEM_ERR_NOT_FOUND) {
            return rc;
        }
    }

    rc = qcom_smem_find_partition(smem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &part);
    if (rc != QCOM_SMEM_OK) return rc;
    return qcom_smem_partition_get_item(&part, item_id, out_item);
}

int qcom_smem_alloc_item(
    const QcomSmemPartition *part,
    uint16_t item_id,
    size_t size,
    QcomSmemItem *out_item
)
{
    if (!part || !part->base) return QCOM_SMEM_ERR_NULL;
    if (size == 0u || part->size < QCOM_SMEM_PART_HDR_BYTES) return QCOM_SMEM_ERR_BAD_ARG;

    if (rd_le32(part->base + 0u) != QCOM_SMEM_PART_MAGIC_LE) {
        return QCOM_SMEM_ERR_BAD_PARTITION;
    }

    const uint32_t hdr_size = rd_le32(part->base + 8u);
    const uint32_t free_uncached = rd_le32(part->base + 12u);
    const uint32_t free_cached = rd_le32(part->base + 16u);
    if ((size_t)hdr_size != part->size ||
        free_uncached < QCOM_SMEM_PART_HDR_BYTES ||
        free_uncached > free_cached ||
        free_cached > hdr_size) {
        return QCOM_SMEM_ERR_BAD_PARTITION;
    }

    /* Walk existing uncached entries to verify integrity and prevent duplicates. */
    QcomSmemItem existing;
    const int find_rc = qcom_smem_partition_get_item(part, item_id, &existing);
    if (find_rc == QCOM_SMEM_OK) return QCOM_SMEM_ERR_EXISTS;
    if (find_rc != QCOM_SMEM_ERR_NOT_FOUND) return find_rc;

    uint64_t aligned_size = 0u;
    if (!align_up_u64((uint64_t)size, 8u, &aligned_size) || aligned_size > UINT32_MAX) {
        return QCOM_SMEM_ERR_OVERFLOW;
    }

    uint64_t alloc_bytes = 0u;
    uint64_t new_free = 0u;
    if (add_u64_ovf(QCOM_SMEM_PRIV_ENTRY_BYTES, aligned_size, &alloc_bytes) ||
        add_u64_ovf((uint64_t)free_uncached, alloc_bytes, &new_free)) {
        return QCOM_SMEM_ERR_OVERFLOW;
    }
    if (new_free > (uint64_t)free_cached) {
        return QCOM_SMEM_ERR_NO_SPACE;
    }

    uint8_t *hdr = part->base + free_uncached;
    uint8_t *data = hdr + QCOM_SMEM_PRIV_ENTRY_BYTES;
    memset(data, 0, (size_t)aligned_size);

    wr_le16(hdr + 0u, QCOM_SMEM_PRIVATE_CANARY);
    wr_le16(hdr + 2u, item_id);
    wr_le32(hdr + 4u, (uint32_t)aligned_size);
    wr_le16(hdr + 8u, (uint16_t)(aligned_size - (uint64_t)size));
    wr_le16(hdr + 10u, 0u);
    wr_le32(hdr + 12u, 0u);

    /* Publish header before advancing offset_free_uncached (matches smem.c:450). */
    __atomic_thread_fence(__ATOMIC_RELEASE);
    wr_le32(part->base + 12u, (uint32_t)new_free);

    if (out_item) {
        out_item->data = data;
        out_item->size = size;
        out_item->offset_in_partition = free_uncached + QCOM_SMEM_PRIV_ENTRY_BYTES;
        out_item->item_id = item_id;
        out_item->cached = false;
    }
    return QCOM_SMEM_OK;
}

int qcom_smem_find_glink_xprt(
    const QcomSmemRegion *smem,
    uint16_t local_host,
    uint16_t remote_host,
    QcomSmemGlinkXprt *out_xprt
)
{
    if (!smem || !out_xprt) return QCOM_SMEM_ERR_NULL;
    memset(out_xprt, 0, sizeof(*out_xprt));

    QcomSmemPartition part;
    int rc = qcom_smem_find_partition(smem, local_host, remote_host, &part);
    if (rc != QCOM_SMEM_OK) return rc;

    QcomSmemItem desc_item;
    QcomSmemItem fifo0_item;
    QcomSmemItem fifo1_item;

    rc = qcom_smem_partition_get_item(&part, QCOM_SMEM_GLINK_NATIVE_XPRT_DESCRIPTOR, &desc_item);
    if (rc != QCOM_SMEM_OK) return rc;
    if (desc_item.size != QCOM_SMEM_GLINK_DESC_BYTES) {
        return QCOM_SMEM_ERR_BAD_PARTITION;
    }

    rc = qcom_smem_partition_get_item(&part, QCOM_SMEM_GLINK_NATIVE_XPRT_FIFO_0, &fifo0_item);
    if (rc != QCOM_SMEM_OK) return rc;
    if (fifo0_item.size < QCOM_SMEM_GLINK_MIN_FIFO_BYTES || (fifo0_item.size & 7u) != 0u) {
        return QCOM_SMEM_ERR_BAD_PARTITION;
    }

    rc = qcom_smem_partition_get_item(&part, QCOM_SMEM_GLINK_NATIVE_XPRT_FIFO_1, &fifo1_item);
    if (rc != QCOM_SMEM_OK) return rc;
    if (fifo1_item.size < QCOM_SMEM_GLINK_MIN_FIFO_BYTES || (fifo1_item.size & 7u) != 0u) {
        return QCOM_SMEM_ERR_BAD_PARTITION;
    }

    /* Defensive check: descriptor and both FIFOs must be strictly disjoint. */
    if (spans_overlap(desc_item.data, desc_item.size, fifo0_item.data, fifo0_item.size) ||
        spans_overlap(desc_item.data, desc_item.size, fifo1_item.data, fifo1_item.size) ||
        spans_overlap(fifo0_item.data, fifo0_item.size, fifo1_item.data, fifo1_item.size)) {
        return QCOM_SMEM_ERR_BAD_PARTITION;
    }

    out_xprt->partition = part;
    out_xprt->desc_ptr = desc_item.data;
    out_xprt->desc_size = desc_item.size;
    out_xprt->fifo0_ptr = fifo0_item.data;
    out_xprt->fifo0_size = fifo0_item.size;
    out_xprt->fifo1_ptr = fifo1_item.data;
    out_xprt->fifo1_size = fifo1_item.size;
    return QCOM_SMEM_OK;
}
