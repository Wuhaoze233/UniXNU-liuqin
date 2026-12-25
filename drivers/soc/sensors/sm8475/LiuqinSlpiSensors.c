/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Xiaomi Pad 6 Pro (liuqin, Qualcomm SM8475 / Snapdragon 8+ Gen 1)
 * Phase 5 SM8475 SLPI/SSC Sensor Sample Decoder, 4-Orientation Auto-Rotation
 * Engine, and ALS Auto-Brightness Target Advisor.
 *
 * Pure ISO C11, zero dynamic allocation, zero floating point.
 */

#include "LiuqinSlpiSensors.h"

#include <string.h>

/* -------------------------------------------------------------------------
 * Freestanding Little-Endian Wire Helpers
 * ------------------------------------------------------------------------- */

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

static int32_t rd_i32_le(const uint8_t *p)
{
    const uint32_t u = rd32_le(p);
    int32_t s = 0;
    memcpy(&s, &u, sizeof(s));
    return s;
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

static void wr_i32_le(uint8_t *p, int32_t v)
{
    uint32_t u = 0u;
    memcpy(&u, &v, sizeof(u));
    wr32_le(p, u);
}

static void wr64_le(uint8_t *p, uint64_t v)
{
    wr32_le(p, (uint32_t)(v & 0xFFFFFFFFULL));
    wr32_le(p + 4u, (uint32_t)((v >> 32u) & 0xFFFFFFFFULL));
}

static int64_t abs_i64(int64_t v)
{
    return (v < 0) ? -v : v;
}

static int64_t round_div_q16(int64_t q16_val)
{
    if (q16_val >= 0) {
        return (q16_val + (LIUQIN_Q16_ONE / 2)) / LIUQIN_Q16_ONE;
    }
    return -(((-q16_val) + (LIUQIN_Q16_ONE / 2)) / LIUQIN_Q16_ONE);
}

static int64_t ema_step_i64_q16(int64_t prev_q16, int64_t sample_q16, uint32_t alpha_q16)
{
    const int64_t diff = sample_q16 - prev_q16;
    const int64_t a = (int64_t)alpha_q16;
    int64_t step = 0;
    if (diff >= 0) {
        step = (diff * a + (LIUQIN_Q16_ONE / 2)) / LIUQIN_Q16_ONE;
    } else {
        step = -(((-diff) * a + (LIUQIN_Q16_ONE / 2)) / LIUQIN_Q16_ONE);
    }
    return prev_q16 + step;
}

static uint64_t ema_step_u64_q16(uint64_t prev_q16, uint64_t sample_q16, uint32_t alpha_q16)
{
    const uint64_t a = (uint64_t)alpha_q16;
    if (sample_q16 >= prev_q16) {
        const uint64_t diff = sample_q16 - prev_q16;
        const uint64_t step = (diff * a + (uint64_t)(LIUQIN_Q16_ONE / 2)) / (uint64_t)LIUQIN_Q16_ONE;
        return prev_q16 + step;
    }
    const uint64_t diff = prev_q16 - sample_q16;
    const uint64_t step = (diff * a + (uint64_t)(LIUQIN_Q16_ONE / 2)) / (uint64_t)LIUQIN_Q16_ONE;
    return (step >= prev_q16) ? 0ULL : (prev_q16 - step);
}

/* -------------------------------------------------------------------------
 * QMI / SSC Sensor Sample Wire Decoder & Encoder
 * ------------------------------------------------------------------------- */

static bool valid_accel_range(int32_t ax, int32_t ay, int32_t az)
{
    return abs_i64((int64_t)ax) <= (int64_t)LIUQIN_SLPI_ACCEL_MAX_ABS_MG &&
           abs_i64((int64_t)ay) <= (int64_t)LIUQIN_SLPI_ACCEL_MAX_ABS_MG &&
           abs_i64((int64_t)az) <= (int64_t)LIUQIN_SLPI_ACCEL_MAX_ABS_MG;
}

static bool valid_gyro_range(int32_t gx, int32_t gy, int32_t gz)
{
    return abs_i64((int64_t)gx) <= (int64_t)LIUQIN_SLPI_GYRO_MAX_ABS_MDPS &&
           abs_i64((int64_t)gy) <= (int64_t)LIUQIN_SLPI_GYRO_MAX_ABS_MDPS &&
           abs_i64((int64_t)gz) <= (int64_t)LIUQIN_SLPI_GYRO_MAX_ABS_MDPS;
}

LiuqinSlpiStatus liuqin_slpi_decode_qmi_sample(const uint8_t *buf,
                                               size_t len,
                                               LiuqinSlpiSample *out_sample)
{
    if (!buf || !out_sample) {
        return LIUQIN_SLPI_ERR_NULL;
    }
    memset(out_sample, 0, sizeof(*out_sample));

    if (len < LIUQIN_QMI_HDR_BYTES) {
        return LIUQIN_SLPI_ERR_TRUNCATED;
    }
    if (len > LIUQIN_QMI_MAX_PACKET_BYTES) {
        return LIUQIN_SLPI_ERR_RANGE;
    }

    const uint8_t cntl_flag    = buf[0];
    const uint16_t txn_id      = rd16_le(buf + 1u);
    const uint16_t msg_id      = rd16_le(buf + 3u);
    const uint16_t payload_len = rd16_le(buf + 5u);

    if (cntl_flag != LIUQIN_QMI_CNTL_IND || msg_id != LIUQIN_QMI_MSG_SNS_CLIENT_IND) {
        return LIUQIN_SLPI_ERR_BAD_HEADER;
    }
    if ((size_t)payload_len + LIUQIN_QMI_HDR_BYTES != len) {
        return LIUQIN_SLPI_ERR_TRUNCATED;
    }

    LiuqinSlpiSample tmp;
    memset(&tmp, 0, sizeof(tmp));
    tmp.txn_id = txn_id;
    tmp.msg_id = msg_id;

    bool seen_type    = false;
    bool seen_payload = false;
    bool seen_ts      = false;
    bool seen_client  = false;
    bool seen_acc     = false;
    bool seen_status  = false;
    bool seen_seq     = false;
    LiuqinSlpiSensorType declared_type = LIUQIN_SLPI_SENSOR_NONE;
    LiuqinSlpiSensorType payload_type  = LIUQIN_SLPI_SENSOR_NONE;

    size_t off = LIUQIN_QMI_HDR_BYTES;
    const size_t end = LIUQIN_QMI_HDR_BYTES + (size_t)payload_len;

    while (off < end) {
        if (end - off < LIUQIN_QMI_TLV_HDR_BYTES) {
            return LIUQIN_SLPI_ERR_TRUNCATED;
        }
        const uint8_t tlv_type = buf[off];
        const uint16_t tlv_len = rd16_le(buf + off + 1u);
        off += LIUQIN_QMI_TLV_HDR_BYTES;

        if ((size_t)tlv_len > end - off) {
            return LIUQIN_SLPI_ERR_TRUNCATED;
        }
        const uint8_t *val = buf + off;
        off += (size_t)tlv_len;

        switch (tlv_type) {
        case LIUQIN_SSC_TLV_CLIENT_ID:
            if (seen_client) {
                return LIUQIN_SLPI_ERR_DUPLICATE;
            }
            if (tlv_len != 4u) {
                return LIUQIN_SLPI_ERR_BAD_TLV;
            }
            tmp.client_id = rd32_le(val);
            seen_client = true;
            break;

        case LIUQIN_SSC_TLV_SENSOR_TYPE:
            if (seen_type) {
                return LIUQIN_SLPI_ERR_DUPLICATE;
            }
            if (tlv_len != 1u) {
                return LIUQIN_SLPI_ERR_BAD_TLV;
            }
            if (val[0] != (uint8_t)LIUQIN_SLPI_SENSOR_ACCEL &&
                val[0] != (uint8_t)LIUQIN_SLPI_SENSOR_GYRO &&
                val[0] != (uint8_t)LIUQIN_SLPI_SENSOR_ALS) {
                return LIUQIN_SLPI_ERR_BAD_TLV;
            }
            declared_type = (LiuqinSlpiSensorType)val[0];
            seen_type = true;
            break;

        case LIUQIN_SSC_TLV_TIMESTAMP_NS:
            if (seen_ts) {
                return LIUQIN_SLPI_ERR_DUPLICATE;
            }
            if (tlv_len != 8u) {
                return LIUQIN_SLPI_ERR_BAD_TLV;
            }
            tmp.timestamp_ns  = rd64_le(val);
            tmp.has_timestamp = true;
            seen_ts = true;
            break;

        case LIUQIN_SSC_TLV_ACCEL_MG:
            if (seen_payload) {
                return LIUQIN_SLPI_ERR_DUPLICATE;
            }
            if (tlv_len != 12u) {
                return LIUQIN_SLPI_ERR_BAD_TLV;
            }
            tmp.data.accel.ax_mg = rd_i32_le(val + 0u);
            tmp.data.accel.ay_mg = rd_i32_le(val + 4u);
            tmp.data.accel.az_mg = rd_i32_le(val + 8u);
            if (!valid_accel_range(tmp.data.accel.ax_mg,
                                   tmp.data.accel.ay_mg,
                                   tmp.data.accel.az_mg)) {
                return LIUQIN_SLPI_ERR_RANGE;
            }
            payload_type = LIUQIN_SLPI_SENSOR_ACCEL;
            seen_payload = true;
            break;

        case LIUQIN_SSC_TLV_GYRO_MDPS:
            if (seen_payload) {
                return LIUQIN_SLPI_ERR_DUPLICATE;
            }
            if (tlv_len != 12u) {
                return LIUQIN_SLPI_ERR_BAD_TLV;
            }
            tmp.data.gyro.gx_mdps = rd_i32_le(val + 0u);
            tmp.data.gyro.gy_mdps = rd_i32_le(val + 4u);
            tmp.data.gyro.gz_mdps = rd_i32_le(val + 8u);
            if (!valid_gyro_range(tmp.data.gyro.gx_mdps,
                                  tmp.data.gyro.gy_mdps,
                                  tmp.data.gyro.gz_mdps)) {
                return LIUQIN_SLPI_ERR_RANGE;
            }
            payload_type = LIUQIN_SLPI_SENSOR_GYRO;
            seen_payload = true;
            break;

        case LIUQIN_SSC_TLV_ALS_MLUX:
            if (seen_payload) {
                return LIUQIN_SLPI_ERR_DUPLICATE;
            }
            if (tlv_len != 4u) {
                return LIUQIN_SLPI_ERR_BAD_TLV;
            }
            tmp.data.als.mlux = rd32_le(val);
            if (tmp.data.als.mlux > LIUQIN_SLPI_ALS_WIRE_MAX_MLUX) {
                return LIUQIN_SLPI_ERR_RANGE;
            }
            payload_type = LIUQIN_SLPI_SENSOR_ALS;
            seen_payload = true;
            break;

        case LIUQIN_SSC_TLV_ACCURACY:
            if (seen_acc) {
                return LIUQIN_SLPI_ERR_DUPLICATE;
            }
            if (tlv_len != 1u || val[0] > 3u) {
                return LIUQIN_SLPI_ERR_BAD_TLV;
            }
            tmp.accuracy = val[0];
            seen_acc = true;
            break;

        case LIUQIN_SSC_TLV_SAMPLE_STATUS:
            if (seen_status) {
                return LIUQIN_SLPI_ERR_DUPLICATE;
            }
            if (tlv_len != 4u) {
                return LIUQIN_SLPI_ERR_BAD_TLV;
            }
            tmp.sample_status = rd_i32_le(val);
            seen_status = true;
            break;

        case LIUQIN_SSC_TLV_BATCH_SEQ:
            if (seen_seq) {
                return LIUQIN_SLPI_ERR_DUPLICATE;
            }
            if (tlv_len != 4u) {
                return LIUQIN_SLPI_ERR_BAD_TLV;
            }
            tmp.batch_seq = rd32_le(val);
            seen_seq = true;
            break;

        default:
            /* Unknown optional vendor TLVs (>= 0x80) may be safely skipped if bounds-valid;
             * unknown mandatory/low-range TLVs (< 0x80) are rejected strictly. */
            if (tlv_type < 0x80u) {
                return LIUQIN_SLPI_ERR_BAD_TLV;
            }
            break;
        }
    }

    if (!seen_payload || !seen_ts) {
        return LIUQIN_SLPI_ERR_MISSING_FIELD;
    }
    if (seen_type && declared_type != payload_type) {
        return LIUQIN_SLPI_ERR_BAD_TLV;
    }

    tmp.sensor_type = payload_type;
    *out_sample = tmp;
    return LIUQIN_SLPI_OK;
}

static LiuqinSlpiStatus append_tlv(uint8_t *buf,
                                   size_t cap,
                                   size_t *off,
                                   uint8_t type,
                                   const uint8_t *val,
                                   uint16_t val_len)
{
    const size_t need = LIUQIN_QMI_TLV_HDR_BYTES + (size_t)val_len;
    if (*off > cap || need > cap - *off) {
        return LIUQIN_SLPI_ERR_TOO_SMALL;
    }
    buf[*off] = type;
    wr16_le(buf + *off + 1u, val_len);
    if (val_len > 0u) {
        memcpy(buf + *off + LIUQIN_QMI_TLV_HDR_BYTES, val, (size_t)val_len);
    }
    *off += need;
    return LIUQIN_SLPI_OK;
}

LiuqinSlpiStatus liuqin_slpi_encode_qmi_sample(const LiuqinSlpiSample *sample,
                                               uint8_t *out_buf,
                                               size_t out_cap,
                                               size_t *out_len)
{
    if (!sample || !out_buf || !out_len) {
        return LIUQIN_SLPI_ERR_NULL;
    }
    *out_len = 0u;
    if (out_cap < LIUQIN_QMI_HDR_BYTES) {
        return LIUQIN_SLPI_ERR_TOO_SMALL;
    }
    if (sample->accuracy > 3u) {
        return LIUQIN_SLPI_ERR_RANGE;
    }

    uint8_t data_tag = 0u;
    uint8_t data_bytes[12];
    uint16_t data_len = 0u;

    switch (sample->sensor_type) {
    case LIUQIN_SLPI_SENSOR_ACCEL:
        if (!valid_accel_range(sample->data.accel.ax_mg,
                               sample->data.accel.ay_mg,
                               sample->data.accel.az_mg)) {
            return LIUQIN_SLPI_ERR_RANGE;
        }
        data_tag = LIUQIN_SSC_TLV_ACCEL_MG;
        wr_i32_le(data_bytes + 0u, sample->data.accel.ax_mg);
        wr_i32_le(data_bytes + 4u, sample->data.accel.ay_mg);
        wr_i32_le(data_bytes + 8u, sample->data.accel.az_mg);
        data_len = 12u;
        break;

    case LIUQIN_SLPI_SENSOR_GYRO:
        if (!valid_gyro_range(sample->data.gyro.gx_mdps,
                              sample->data.gyro.gy_mdps,
                              sample->data.gyro.gz_mdps)) {
            return LIUQIN_SLPI_ERR_RANGE;
        }
        data_tag = LIUQIN_SSC_TLV_GYRO_MDPS;
        wr_i32_le(data_bytes + 0u, sample->data.gyro.gx_mdps);
        wr_i32_le(data_bytes + 4u, sample->data.gyro.gy_mdps);
        wr_i32_le(data_bytes + 8u, sample->data.gyro.gz_mdps);
        data_len = 12u;
        break;

    case LIUQIN_SLPI_SENSOR_ALS:
        if (sample->data.als.mlux > LIUQIN_SLPI_ALS_WIRE_MAX_MLUX) {
            return LIUQIN_SLPI_ERR_RANGE;
        }
        data_tag = LIUQIN_SSC_TLV_ALS_MLUX;
        wr32_le(data_bytes, sample->data.als.mlux);
        data_len = 4u;
        break;

    default:
        return LIUQIN_SLPI_ERR_INVALID_ARG;
    }

    size_t off = LIUQIN_QMI_HDR_BYTES;
    uint8_t tmp4[4];
    uint8_t tmp8[8];
    const uint8_t type_b = (uint8_t)sample->sensor_type;

    wr32_le(tmp4, sample->client_id);
    LiuqinSlpiStatus st = append_tlv(out_buf, out_cap, &off, LIUQIN_SSC_TLV_CLIENT_ID, tmp4, 4u);
    if (st != LIUQIN_SLPI_OK) return st;

    st = append_tlv(out_buf, out_cap, &off, LIUQIN_SSC_TLV_SENSOR_TYPE, &type_b, 1u);
    if (st != LIUQIN_SLPI_OK) return st;

    wr64_le(tmp8, sample->timestamp_ns);
    st = append_tlv(out_buf, out_cap, &off, LIUQIN_SSC_TLV_TIMESTAMP_NS, tmp8, 8u);
    if (st != LIUQIN_SLPI_OK) return st;

    st = append_tlv(out_buf, out_cap, &off, data_tag, data_bytes, data_len);
    if (st != LIUQIN_SLPI_OK) return st;

    st = append_tlv(out_buf, out_cap, &off, LIUQIN_SSC_TLV_ACCURACY, &sample->accuracy, 1u);
    if (st != LIUQIN_SLPI_OK) return st;

    wr_i32_le(tmp4, sample->sample_status);
    st = append_tlv(out_buf, out_cap, &off, LIUQIN_SSC_TLV_SAMPLE_STATUS, tmp4, 4u);
    if (st != LIUQIN_SLPI_OK) return st;

    wr32_le(tmp4, sample->batch_seq);
    st = append_tlv(out_buf, out_cap, &off, LIUQIN_SSC_TLV_BATCH_SEQ, tmp4, 4u);
    if (st != LIUQIN_SLPI_OK) return st;

    if (off > LIUQIN_QMI_MAX_PACKET_BYTES) {
        return LIUQIN_SLPI_ERR_RANGE;
    }

    out_buf[0] = LIUQIN_QMI_CNTL_IND;
    wr16_le(out_buf + 1u, sample->txn_id);
    wr16_le(out_buf + 3u, LIUQIN_QMI_MSG_SNS_CLIENT_IND);
    wr16_le(out_buf + 5u, (uint16_t)(off - LIUQIN_QMI_HDR_BYTES));

    *out_len = off;
    return LIUQIN_SLPI_OK;
}

/* -------------------------------------------------------------------------
 * Fixed-Point atan2 Centidegree LUT (0..4500 cdeg, <= 0.01 deg max error)
 * ------------------------------------------------------------------------- */

static const uint16_t kAtanCdegLut[129] = {
       0u,   45u,   90u,  134u,  179u,  224u,  268u,  313u,
     358u,  402u,  447u,  491u,  536u,  580u,  624u,  668u,
     713u,  757u,  800u,  844u,  888u,  932u,  975u, 1019u,
    1062u, 1105u, 1148u, 1191u, 1234u, 1277u, 1319u, 1361u,
    1404u, 1446u, 1488u, 1529u, 1571u, 1612u, 1653u, 1695u,
    1735u, 1776u, 1817u, 1857u, 1897u, 1937u, 1977u, 2016u,
    2056u, 2095u, 2134u, 2172u, 2211u, 2249u, 2287u, 2325u,
    2363u, 2400u, 2438u, 2475u, 2511u, 2548u, 2584u, 2621u,
    2657u, 2692u, 2728u, 2763u, 2798u, 2833u, 2867u, 2902u,
    2936u, 2970u, 3003u, 3037u, 3070u, 3103u, 3136u, 3168u,
    3201u, 3233u, 3264u, 3296u, 3327u, 3359u, 3390u, 3420u,
    3451u, 3481u, 3511u, 3541u, 3571u, 3600u, 3629u, 3658u,
    3687u, 3716u, 3744u, 3772u, 3800u, 3828u, 3855u, 3882u,
    3909u, 3936u, 3963u, 3989u, 4016u, 4042u, 4067u, 4093u,
    4119u, 4144u, 4169u, 4194u, 4218u, 4243u, 4267u, 4291u,
    4315u, 4339u, 4363u, 4386u, 4409u, 4432u, 4455u, 4478u,
    4500u
};

uint32_t liuqin_orient_atan2_cdeg(int32_t x, int32_t y)
{
    const uint64_t ax = (uint64_t)abs_i64((int64_t)x);
    const uint64_t ay = (uint64_t)abs_i64((int64_t)y);
    if (ax == 0ULL && ay == 0ULL) {
        return 0u;
    }

    uint64_t num = 0ULL;
    uint64_t den = 1ULL;
    bool swap = false;
    if (ax <= ay) {
        num  = ax;
        den  = ay;
        swap = false;
    } else {
        num  = ay;
        den  = ax;
        swap = true;
    }

    const uint64_t scaled = num * 128ULL;
    const uint64_t idx    = scaled / den;
    const uint64_t rem    = scaled % den;

    uint32_t ang = 4500u;
    if (idx < 128ULL) {
        const uint32_t v0 = kAtanCdegLut[idx];
        const uint32_t v1 = kAtanCdegLut[idx + 1ULL];
        ang = v0 + (uint32_t)((((uint64_t)(v1 - v0) * rem) + (den / 2ULL)) / den);
    }
    if (swap) {
        ang = 9000u - ang;
    }

    if (x >= 0 && y >= 0) {
        return ang;
    }
    if (x >= 0 && y < 0) {
        return 18000u - ang;
    }
    if (x < 0 && y < 0) {
        return 18000u + ang;
    }
    return (ang == 0u) ? 0u : (36000u - ang);
}

/* -------------------------------------------------------------------------
 * 4-Orientation Auto-Rotation Engine (Fixed-Point, Zero Float)
 * ------------------------------------------------------------------------- */

static bool valid_orientation_enum(LiuqinOrientation o)
{
    return o == LIUQIN_ORIENT_LANDSCAPE_0 ||
           o == LIUQIN_ORIENT_PORTRAIT_90 ||
           o == LIUQIN_ORIENT_LANDSCAPE_180 ||
           o == LIUQIN_ORIENT_PORTRAIT_270;
}

static uint32_t orient_center_cdeg(LiuqinOrientation o)
{
    switch (o) {
    case LIUQIN_ORIENT_LANDSCAPE_0:   return 0u;
    case LIUQIN_ORIENT_PORTRAIT_90:   return 9000u;
    case LIUQIN_ORIENT_LANDSCAPE_180: return 18000u;
    case LIUQIN_ORIENT_PORTRAIT_270:  return 27000u;
    default:                          return 0u;
    }
}

static uint32_t angular_distance_cdeg(uint32_t a, uint32_t b)
{
    uint32_t d = (a >= b) ? (a - b) : (b - a);
    if (d > 18000u) {
        d = 36000u - d;
    }
    return d;
}

void liuqin_orient_default_config(LiuqinOrientationConfig *out_cfg,
                                  LiuqinSlpiMountPreset preset)
{
    if (!out_cfg) {
        return;
    }
    memset(out_cfg, 0, sizeof(*out_cfg));
    if (preset == LIUQIN_SLPI_MOUNT_IDENTITY) {
        static const int8_t kIdentity[9] = {
            1, 0, 0,
            0, 1, 0,
            0, 0, 1
        };
        memcpy(out_cfg->mount_matrix, kIdentity, sizeof(kIdentity));
    } else {
        /* Xiaomi Pad 6 Pro (liuqin) physical portrait panel (1800x2880) ->
         * default landscape 0 deg (2880x1800, DPU panel_rotation=90 deg):
         *   land_x = -raw_y, land_y = +raw_x, land_z = +raw_z  (det = +1). */
        static const int8_t kLiuqinPortraitToLandscape[9] = {
            0, -1, 0,
            1,  0, 0,
            0,  0, 1
        };
        memcpy(out_cfg->mount_matrix,
               kLiuqinPortraitToLandscape,
               sizeof(kLiuqinPortraitToLandscape));
    }
    out_cfg->ema_alpha_q16       = LIUQIN_ORIENT_DEFAULT_ALPHA_Q16;
    out_cfg->flat_z_threshold_mg = LIUQIN_ORIENT_DEFAULT_FLAT_Z_MG;
    out_cfg->hysteresis_deg      = LIUQIN_ORIENT_DEFAULT_HYST_DEG;
    out_cfg->dwell_ms            = LIUQIN_ORIENT_DEFAULT_DWELL_MS;
    out_cfg->min_gravity_mg      = LIUQIN_ORIENT_DEFAULT_MIN_MAG_MG;
    out_cfg->max_gravity_mg      = LIUQIN_ORIENT_DEFAULT_MAX_MAG_MG;
}

bool liuqin_orient_mount_matrix_valid(const int8_t matrix[9])
{
    if (!matrix) {
        return false;
    }
    uint8_t col_used[3] = { 0u, 0u, 0u };
    for (unsigned r = 0u; r < 3u; ++r) {
        unsigned row_nz = 0u;
        for (unsigned c = 0u; c < 3u; ++c) {
            const int8_t v = matrix[r * 3u + c];
            if (v == 0) {
                continue;
            }
            if (v != 1 && v != -1) {
                return false;
            }
            row_nz++;
            col_used[c]++;
        }
        if (row_nz != 1u) {
            return false;
        }
    }
    if (col_used[0] != 1u || col_used[1] != 1u || col_used[2] != 1u) {
        return false;
    }
    const int32_t det =
        (int32_t)matrix[0] * ((int32_t)matrix[4] * matrix[8] - (int32_t)matrix[5] * matrix[7]) -
        (int32_t)matrix[1] * ((int32_t)matrix[3] * matrix[8] - (int32_t)matrix[5] * matrix[6]) +
        (int32_t)matrix[2] * ((int32_t)matrix[3] * matrix[7] - (int32_t)matrix[4] * matrix[6]);
    return det == 1 || det == -1;
}

void liuqin_orient_apply_mount_matrix(const int8_t matrix[9],
                                      int32_t raw_x,
                                      int32_t raw_y,
                                      int32_t raw_z,
                                      int32_t *out_x,
                                      int32_t *out_y,
                                      int32_t *out_z)
{
    const int64_t x = (int64_t)matrix[0] * raw_x + (int64_t)matrix[1] * raw_y + (int64_t)matrix[2] * raw_z;
    const int64_t y = (int64_t)matrix[3] * raw_x + (int64_t)matrix[4] * raw_y + (int64_t)matrix[5] * raw_z;
    const int64_t z = (int64_t)matrix[6] * raw_x + (int64_t)matrix[7] * raw_y + (int64_t)matrix[8] * raw_z;
    if (out_x) *out_x = (int32_t)x;
    if (out_y) *out_y = (int32_t)y;
    if (out_z) *out_z = (int32_t)z;
}

uint32_t liuqin_orient_to_panel_rotation(LiuqinOrientation orient)
{
    /* Default landscape 0 deg (2880x1800) maps to DPU panel_rotation = 90 deg. */
    if (!valid_orientation_enum(orient)) {
        return 90u;
    }
    return ((uint32_t)orient + 90u) % 360u;
}

void liuqin_orient_dimensions(LiuqinOrientation orient,
                              uint32_t *out_width,
                              uint32_t *out_height)
{
    const bool is_portrait = (orient == LIUQIN_ORIENT_PORTRAIT_90 ||
                              orient == LIUQIN_ORIENT_PORTRAIT_270);
    if (out_width) {
        *out_width = is_portrait ? LIUQIN_SENSORS_PANEL_PORTRAIT_W : LIUQIN_SENSORS_LANDSCAPE_W;
    }
    if (out_height) {
        *out_height = is_portrait ? LIUQIN_SENSORS_PANEL_PORTRAIT_H : LIUQIN_SENSORS_LANDSCAPE_H;
    }
}

static LiuqinOrientation resolve_effective_orientation(const LiuqinOrientationEngine *eng)
{
    /* Strict hardware policy precedence:
     *   1. Magnetic Keyboard Cover attached -> force 0 deg landscape (2880x1800)
     *   2. Rotation Lock active             -> hold locked_orientation
     *   3. Normal auto-rotation             -> follow sensor_orientation */
    if (eng->keyboard_docked) {
        return LIUQIN_ORIENT_LANDSCAPE_0;
    }
    if (eng->rotation_lock) {
        return eng->locked_orientation;
    }
    return eng->sensor_orientation;
}

static void fill_orient_step(const LiuqinOrientationEngine *eng,
                             bool changed,
                             bool ignored,
                             LiuqinOrientationStepResult *out_res)
{
    if (!out_res) {
        return;
    }
    out_res->effective_orientation = eng->effective_orientation;
    out_res->sensor_orientation    = eng->sensor_orientation;
    out_res->panel_rotation_deg    = liuqin_orient_to_panel_rotation(eng->effective_orientation);
    liuqin_orient_dimensions(eng->effective_orientation,
                             &out_res->logical_width,
                             &out_res->logical_height);
    out_res->angle_cdeg            = eng->last_angle_cdeg;
    out_res->orientation_changed   = changed;
    out_res->is_flat               = eng->is_flat;
    out_res->pending_active        = eng->pending_valid;
    out_res->suspended             = eng->lid_closed;
    out_res->sample_ignored        = ignored;
}

LiuqinSlpiStatus liuqin_orient_init(LiuqinOrientationEngine *eng,
                                    const LiuqinOrientationConfig *cfg)
{
    if (!eng) {
        return LIUQIN_SLPI_ERR_NULL;
    }
    LiuqinOrientationConfig local_cfg;
    if (cfg) {
        local_cfg = *cfg;
    } else {
        liuqin_orient_default_config(&local_cfg, LIUQIN_SLPI_MOUNT_LIUQIN_PORTRAIT);
    }

    if (!liuqin_orient_mount_matrix_valid(local_cfg.mount_matrix) ||
        local_cfg.ema_alpha_q16 == 0u ||
        local_cfg.ema_alpha_q16 > (uint32_t)LIUQIN_Q16_ONE ||
        local_cfg.flat_z_threshold_mg <= 0 ||
        local_cfg.flat_z_threshold_mg > 1500 ||
        local_cfg.hysteresis_deg > 35u ||
        local_cfg.dwell_ms > 10000u ||
        local_cfg.min_gravity_mg < 0 ||
        local_cfg.max_gravity_mg <= local_cfg.min_gravity_mg ||
        local_cfg.max_gravity_mg > LIUQIN_SLPI_ACCEL_MAX_ABS_MG) {
        return LIUQIN_SLPI_ERR_INVALID_ARG;
    }

    memset(eng, 0, sizeof(*eng));
    eng->cfg                   = local_cfg;
    eng->initialized           = true;
    eng->sensor_orientation    = LIUQIN_ORIENT_LANDSCAPE_0;
    eng->locked_orientation    = LIUQIN_ORIENT_LANDSCAPE_0;
    eng->effective_orientation = LIUQIN_ORIENT_LANDSCAPE_0;
    return LIUQIN_SLPI_OK;
}

LiuqinSlpiStatus liuqin_orient_set_mount_matrix(LiuqinOrientationEngine *eng,
                                                const int8_t matrix[9])
{
    if (!eng || !matrix) {
        return LIUQIN_SLPI_ERR_NULL;
    }
    if (!eng->initialized) {
        return LIUQIN_SLPI_ERR_STATE;
    }
    if (!liuqin_orient_mount_matrix_valid(matrix)) {
        return LIUQIN_SLPI_ERR_INVALID_ARG;
    }
    memcpy(eng->cfg.mount_matrix, matrix, 9u);
    eng->filter_seeded = false;
    eng->pending_valid = false;
    return LIUQIN_SLPI_OK;
}

LiuqinSlpiStatus liuqin_orient_update(LiuqinOrientationEngine *eng,
                                      int32_t raw_ax_mg,
                                      int32_t raw_ay_mg,
                                      int32_t raw_az_mg,
                                      uint64_t timestamp_ns,
                                      LiuqinOrientationStepResult *out_res)
{
    if (!eng) {
        return LIUQIN_SLPI_ERR_NULL;
    }
    if (!eng->initialized) {
        return LIUQIN_SLPI_ERR_STATE;
    }
    if (!valid_accel_range(raw_ax_mg, raw_ay_mg, raw_az_mg)) {
        return LIUQIN_SLPI_ERR_RANGE;
    }

    /* Policy override: Hall Lid closed suspends sensor polling completely. */
    if (eng->lid_closed) {
        eng->samples_dropped_lid++;
        fill_orient_step(eng, false, true, out_res);
        return LIUQIN_SLPI_OK;
    }

    if (eng->filter_seeded && timestamp_ns < eng->last_sample_ns) {
        return LIUQIN_SLPI_ERR_INVALID_ARG;
    }

    int32_t lx = 0, ly = 0, lz = 0;
    liuqin_orient_apply_mount_matrix(eng->cfg.mount_matrix,
                                     raw_ax_mg, raw_ay_mg, raw_az_mg,
                                     &lx, &ly, &lz);

    /* Reject free-fall (< min_gravity) and hard-shake/impact (> max_gravity) bursts. */
    const uint64_t mag_sq = (uint64_t)((int64_t)lx * (int64_t)lx) +
                            (uint64_t)((int64_t)ly * (int64_t)ly) +
                            (uint64_t)((int64_t)lz * (int64_t)lz);
    const uint64_t min_sq = (uint64_t)eng->cfg.min_gravity_mg * (uint64_t)eng->cfg.min_gravity_mg;
    const uint64_t max_sq = (uint64_t)eng->cfg.max_gravity_mg * (uint64_t)eng->cfg.max_gravity_mg;
    if (mag_sq < min_sq || mag_sq > max_sq) {
        eng->samples_rejected_mag++;
        fill_orient_step(eng, false, true, out_res);
        return LIUQIN_SLPI_OK;
    }

    const int64_t sx_q16 = (int64_t)lx * (int64_t)LIUQIN_Q16_ONE;
    const int64_t sy_q16 = (int64_t)ly * (int64_t)LIUQIN_Q16_ONE;
    const int64_t sz_q16 = (int64_t)lz * (int64_t)LIUQIN_Q16_ONE;

    if (!eng->filter_seeded) {
        eng->filt_x_q16    = sx_q16;
        eng->filt_y_q16    = sy_q16;
        eng->filt_z_q16    = sz_q16;
        eng->filter_seeded = true;
    } else {
        eng->filt_x_q16 = ema_step_i64_q16(eng->filt_x_q16, sx_q16, eng->cfg.ema_alpha_q16);
        eng->filt_y_q16 = ema_step_i64_q16(eng->filt_y_q16, sy_q16, eng->cfg.ema_alpha_q16);
        eng->filt_z_q16 = ema_step_i64_q16(eng->filt_z_q16, sz_q16, eng->cfg.ema_alpha_q16);
    }

    eng->filt_x_mg = (int32_t)round_div_q16(eng->filt_x_q16);
    eng->filt_y_mg = (int32_t)round_div_q16(eng->filt_y_q16);
    eng->filt_z_mg = (int32_t)round_div_q16(eng->filt_z_q16);
    eng->last_sample_ns = timestamp_ns;
    eng->samples_accepted++;

    /* Flat-on-table Z-axis deadzone: |az| > 820 mg holds previous orientation. */
    if (abs_i64((int64_t)eng->filt_z_mg) > (int64_t)eng->cfg.flat_z_threshold_mg ||
        (eng->filt_x_mg == 0 && eng->filt_y_mg == 0)) {
        eng->is_flat       = true;
        eng->pending_valid = false;
        fill_orient_step(eng, false, false, out_res);
        return LIUQIN_SLPI_OK;
    }
    eng->is_flat = false;

    const uint32_t angle_cdeg = liuqin_orient_atan2_cdeg(eng->filt_x_mg, eng->filt_y_mg);
    eng->last_angle_cdeg = angle_cdeg;

    /* Policy overrides: keyboard cover docked or rotation locked suppress gravity flips. */
    if (eng->keyboard_docked || eng->rotation_lock) {
        eng->pending_valid = false;
        eng->effective_orientation = resolve_effective_orientation(eng);
        fill_orient_step(eng, false, false, out_res);
        return LIUQIN_SLPI_OK;
    }

    const uint32_t hyst_cdeg  = eng->cfg.hysteresis_deg * 100u;
    const uint32_t hold_limit = 4500u + hyst_cdeg;
    const uint32_t enter_band = 4500u - hyst_cdeg;
    const uint32_t cur_center = orient_center_cdeg(eng->sensor_orientation);

    /* Stay inside current orientation's hysteresis band around 45 deg diagonals. */
    if (angular_distance_cdeg(angle_cdeg, cur_center) <= hold_limit) {
        eng->pending_valid = false;
        fill_orient_step(eng, false, false, out_res);
        return LIUQIN_SLPI_OK;
    }

    static const LiuqinOrientation kAllOrients[4] = {
        LIUQIN_ORIENT_LANDSCAPE_0,
        LIUQIN_ORIENT_PORTRAIT_90,
        LIUQIN_ORIENT_LANDSCAPE_180,
        LIUQIN_ORIENT_PORTRAIT_270
    };

    bool found_cand = false;
    LiuqinOrientation cand = eng->sensor_orientation;
    uint32_t best_dist = 36000u;
    for (unsigned i = 0u; i < 4u; ++i) {
        if (kAllOrients[i] == eng->sensor_orientation) {
            continue;
        }
        const uint32_t d = angular_distance_cdeg(angle_cdeg, orient_center_cdeg(kAllOrients[i]));
        if (d <= enter_band && d < best_dist) {
            best_dist  = d;
            cand       = kAllOrients[i];
            found_cand = true;
        }
    }

    if (!found_cand) {
        eng->pending_valid = false;
        fill_orient_step(eng, false, false, out_res);
        return LIUQIN_SLPI_OK;
    }

    bool changed = false;
    const uint64_t dwell_ns = (uint64_t)eng->cfg.dwell_ms * 1000000ULL;

    if (!eng->pending_valid || eng->pending_orientation != cand) {
        eng->pending_valid       = true;
        eng->pending_orientation = cand;
        eng->pending_since_ns    = timestamp_ns;
    }

    if (timestamp_ns - eng->pending_since_ns >= dwell_ns) {
        const LiuqinOrientation prev_eff = eng->effective_orientation;
        eng->sensor_orientation    = cand;
        eng->pending_valid         = false;
        eng->effective_orientation = resolve_effective_orientation(eng);
        eng->rotation_commits++;
        changed = (eng->effective_orientation != prev_eff);
    }

    fill_orient_step(eng, changed, false, out_res);
    return LIUQIN_SLPI_OK;
}

bool liuqin_orient_set_rotation_lock(LiuqinOrientationEngine *eng, bool locked)
{
    if (!eng || !eng->initialized) {
        return false;
    }
    const LiuqinOrientation prev_eff = eng->effective_orientation;
    if (locked && !eng->rotation_lock) {
        eng->locked_orientation = eng->effective_orientation;
    }
    eng->rotation_lock = locked;
    if (locked) {
        eng->pending_valid = false;
    }
    eng->effective_orientation = resolve_effective_orientation(eng);
    return eng->effective_orientation != prev_eff;
}

bool liuqin_orient_set_locked_orientation(LiuqinOrientationEngine *eng,
                                          LiuqinOrientation orient)
{
    if (!eng || !eng->initialized || !valid_orientation_enum(orient)) {
        return false;
    }
    const LiuqinOrientation prev_eff = eng->effective_orientation;
    eng->locked_orientation    = orient;
    eng->rotation_lock         = true;
    eng->pending_valid         = false;
    eng->effective_orientation = resolve_effective_orientation(eng);
    return eng->effective_orientation != prev_eff;
}

bool liuqin_orient_set_keyboard_docked(LiuqinOrientationEngine *eng, bool docked)
{
    if (!eng || !eng->initialized) {
        return false;
    }
    const LiuqinOrientation prev_eff = eng->effective_orientation;
    eng->keyboard_docked = docked;
    if (docked) {
        eng->pending_valid = false;
    }
    eng->effective_orientation = resolve_effective_orientation(eng);
    return eng->effective_orientation != prev_eff;
}

void liuqin_orient_set_lid_closed(LiuqinOrientationEngine *eng, bool closed)
{
    if (!eng || !eng->initialized) {
        return;
    }
    if (closed) {
        eng->lid_closed    = true;
        eng->pending_valid = false;
    } else if (eng->lid_closed) {
        /* Resuming from lid close: re-seed EMA cleanly on next sample. */
        eng->lid_closed    = false;
        eng->filter_seeded = false;
        eng->pending_valid = false;
    }
}

bool liuqin_orient_is_polling_suspended(const LiuqinOrientationEngine *eng)
{
    return eng ? eng->lid_closed : true;
}

/* -------------------------------------------------------------------------
 * Fixed-Point ALS Auto-Brightness Target Advisor (0..65535 for KTZ8866)
 * ------------------------------------------------------------------------- */

typedef struct AlsAnchor {
    uint32_t mlux;
    uint16_t brightness_u16;
} AlsAnchor;

/* Smooth log-like piecewise fixed-point curve (0 .. 100,000 lux -> 4096 .. 65535).
 * Feeds directly into LiuqinDisplayPipeline's KTZ8866 CIE-1931 11-bit curve. */
static const AlsAnchor kAlsCurve[] = {
    {         0u,  4096u }, /*     0 lux: dark room readable floor (~6.25%) */
    {      1000u,  6554u }, /*     1 lux: ~10% */
    {      5000u, 11796u }, /*     5 lux: ~18% */
    {     20000u, 18350u }, /*    20 lux: ~28% */
    {     60000u, 24904u }, /*    60 lux: ~38% */
    {    150000u, 32768u }, /*   150 lux:  50% */
    {    400000u, 41288u }, /*   400 lux: ~63% */
    {   1000000u, 49152u }, /*  1000 lux:  75% */
    {   3000000u, 55706u }, /*  3000 lux: ~85% */
    {  10000000u, 60948u }, /* 10000 lux: ~93% */
    {  30000000u, 63898u }, /* 30000 lux: ~97.5% */
    { 100000000u, 65535u }  /* 100000 lux: 100% */
};

#define LIUQIN_ALS_CURVE_COUNT (sizeof(kAlsCurve) / sizeof(kAlsCurve[0]))

uint16_t liuqin_als_lux_to_brightness_u16(uint32_t mlux)
{
    if (mlux <= kAlsCurve[0].mlux) {
        return kAlsCurve[0].brightness_u16;
    }
    const size_t last = LIUQIN_ALS_CURVE_COUNT - 1u;
    if (mlux >= kAlsCurve[last].mlux) {
        return kAlsCurve[last].brightness_u16;
    }

    for (size_t i = 0u; i < last; ++i) {
        const uint32_t x0 = kAlsCurve[i].mlux;
        const uint32_t x1 = kAlsCurve[i + 1u].mlux;
        if (mlux >= x0 && mlux <= x1) {
            const uint64_t dx = (uint64_t)(x1 - x0);
            const uint64_t dy = (uint64_t)(kAlsCurve[i + 1u].brightness_u16 - kAlsCurve[i].brightness_u16);
            const uint64_t num = (uint64_t)(mlux - x0) * dy + (dx / 2ULL);
            const uint64_t val = (uint64_t)kAlsCurve[i].brightness_u16 + (num / dx);
            return (val > LIUQIN_ALS_BRIGHTNESS_MAX_U16)
                       ? (uint16_t)LIUQIN_ALS_BRIGHTNESS_MAX_U16
                       : (uint16_t)val;
        }
    }
    return kAlsCurve[last].brightness_u16;
}

static uint16_t apply_als_bias_and_clamp(const LiuqinAlsAdvisor *adv, uint16_t base_u16)
{
    int32_t val = (int32_t)base_u16 + adv->user_bias_u16;
    if (val < (int32_t)adv->cfg.min_brightness_u16) {
        val = (int32_t)adv->cfg.min_brightness_u16;
    }
    if (val > (int32_t)adv->cfg.max_brightness_u16) {
        val = (int32_t)adv->cfg.max_brightness_u16;
    }
    return (uint16_t)val;
}

void liuqin_als_default_config(LiuqinAlsConfig *out_cfg)
{
    if (!out_cfg) {
        return;
    }
    memset(out_cfg, 0, sizeof(*out_cfg));
    out_cfg->rise_alpha_q16     = LIUQIN_ALS_DEFAULT_RISE_ALPHA_Q16;
    out_cfg->fall_alpha_q16     = LIUQIN_ALS_DEFAULT_FALL_ALPHA_Q16;
    out_cfg->rise_hyst_pct      = LIUQIN_ALS_DEFAULT_RISE_HYST_PCT;
    out_cfg->fall_hyst_pct      = LIUQIN_ALS_DEFAULT_FALL_HYST_PCT;
    out_cfg->min_lux_delta_mlux = LIUQIN_ALS_DEFAULT_MIN_LUX_MLUX;
    out_cfg->deadband_u16       = LIUQIN_ALS_DEFAULT_DEADBAND_U16;
    out_cfg->min_brightness_u16 = LIUQIN_ALS_BRIGHTNESS_MIN_U16;
    out_cfg->max_brightness_u16 = LIUQIN_ALS_BRIGHTNESS_MAX_U16;
    out_cfg->rise_dwell_ms      = LIUQIN_ALS_DEFAULT_RISE_DWELL_MS;
    out_cfg->fall_dwell_ms      = LIUQIN_ALS_DEFAULT_FALL_DWELL_MS;
}

LiuqinSlpiStatus liuqin_als_init(LiuqinAlsAdvisor *adv, const LiuqinAlsConfig *cfg)
{
    if (!adv) {
        return LIUQIN_SLPI_ERR_NULL;
    }
    LiuqinAlsConfig local_cfg;
    if (cfg) {
        local_cfg = *cfg;
    } else {
        liuqin_als_default_config(&local_cfg);
    }

    if (local_cfg.rise_alpha_q16 == 0u || local_cfg.rise_alpha_q16 > (uint32_t)LIUQIN_Q16_ONE ||
        local_cfg.fall_alpha_q16 == 0u || local_cfg.fall_alpha_q16 > (uint32_t)LIUQIN_Q16_ONE ||
        local_cfg.rise_hyst_pct > 200u || local_cfg.fall_hyst_pct >= 100u ||
        local_cfg.min_brightness_u16 == 0u ||
        local_cfg.min_brightness_u16 > local_cfg.max_brightness_u16 ||
        local_cfg.rise_dwell_ms > 30000u || local_cfg.fall_dwell_ms > 30000u) {
        return LIUQIN_SLPI_ERR_INVALID_ARG;
    }

    memset(adv, 0, sizeof(*adv));
    adv->cfg         = local_cfg;
    adv->initialized = true;
    adv->enabled     = true;
    adv->target_u16  = apply_als_bias_and_clamp(adv, liuqin_als_lux_to_brightness_u16(150000u));
    return LIUQIN_SLPI_OK;
}

LiuqinSlpiStatus liuqin_als_update(LiuqinAlsAdvisor *adv,
                                   uint32_t mlux,
                                   uint64_t timestamp_ns,
                                   LiuqinAlsStepResult *out_res)
{
    if (!adv) {
        return LIUQIN_SLPI_ERR_NULL;
    }
    if (!adv->initialized) {
        return LIUQIN_SLPI_ERR_STATE;
    }
    if (mlux > LIUQIN_SLPI_ALS_WIRE_MAX_MLUX) {
        return LIUQIN_SLPI_ERR_RANGE;
    }

    const uint32_t clamped_mlux = (mlux > LIUQIN_SLPI_ALS_MAX_MLUX) ? LIUQIN_SLPI_ALS_MAX_MLUX : mlux;

    if (adv->lid_closed) {
        adv->samples_dropped_lid++;
        if (out_res) {
            out_res->filtered_mlux  = adv->filt_mlux;
            out_res->filtered_lux   = adv->filt_mlux / 1000u;
            out_res->target_u16     = adv->target_u16;
            out_res->target_changed = false;
            out_res->suspended      = true;
        }
        return LIUQIN_SLPI_OK;
    }

    if (adv->seeded && timestamp_ns < adv->last_sample_ns) {
        return LIUQIN_SLPI_ERR_INVALID_ARG;
    }

    const uint64_t sample_q16 = (uint64_t)clamped_mlux << LIUQIN_Q16_SHIFT;
    bool target_changed = false;

    if (!adv->seeded) {
        adv->filt_mlux_q16  = sample_q16;
        adv->filt_mlux      = clamped_mlux;
        adv->committed_mlux = clamped_mlux;
        adv->seeded         = true;
        adv->last_sample_ns = timestamp_ns;
        adv->samples_accepted++;

        if (adv->enabled) {
            const uint16_t init_t = apply_als_bias_and_clamp(adv, liuqin_als_lux_to_brightness_u16(clamped_mlux));
            target_changed  = (init_t != adv->target_u16);
            adv->target_u16 = init_t;
            adv->target_updates++;
        }
        if (out_res) {
            out_res->filtered_mlux  = adv->filt_mlux;
            out_res->filtered_lux   = adv->filt_mlux / 1000u;
            out_res->target_u16     = adv->target_u16;
            out_res->target_changed = target_changed;
            out_res->suspended      = false;
        }
        return LIUQIN_SLPI_OK;
    }

    const uint32_t alpha = (sample_q16 >= adv->filt_mlux_q16)
                               ? adv->cfg.rise_alpha_q16
                               : adv->cfg.fall_alpha_q16;
    adv->filt_mlux_q16  = ema_step_u64_q16(adv->filt_mlux_q16, sample_q16, alpha);
    adv->filt_mlux      = (uint32_t)((adv->filt_mlux_q16 + (uint64_t)(LIUQIN_Q16_ONE / 2)) >> LIUQIN_Q16_SHIFT);
    adv->last_sample_ns = timestamp_ns;
    adv->samples_accepted++;

    if (!adv->enabled) {
        adv->pending_valid = false;
        if (out_res) {
            out_res->filtered_mlux  = adv->filt_mlux;
            out_res->filtered_lux   = adv->filt_mlux / 1000u;
            out_res->target_u16     = adv->target_u16;
            out_res->target_changed = false;
            out_res->suspended      = false;
        }
        return LIUQIN_SLPI_OK;
    }

    const uint16_t candidate_u16 = apply_als_bias_and_clamp(adv, liuqin_als_lux_to_brightness_u16(adv->filt_mlux));
    const uint16_t diff_u16 = (candidate_u16 >= adv->target_u16)
                                  ? (uint16_t)(candidate_u16 - adv->target_u16)
                                  : (uint16_t)(adv->target_u16 - candidate_u16);

    bool outside_hyst = false;
    bool rising = (adv->filt_mlux >= adv->committed_mlux);
    if (rising) {
        const uint64_t delta   = (uint64_t)(adv->filt_mlux - adv->committed_mlux);
        const uint64_t rel_req = ((uint64_t)adv->committed_mlux * (uint64_t)adv->cfg.rise_hyst_pct) / 100ULL;
        const uint64_t req     = (rel_req > (uint64_t)adv->cfg.min_lux_delta_mlux)
                                     ? rel_req
                                     : (uint64_t)adv->cfg.min_lux_delta_mlux;
        outside_hyst = (delta >= req) && (diff_u16 >= adv->cfg.deadband_u16);
    } else {
        const uint64_t delta   = (uint64_t)(adv->committed_mlux - adv->filt_mlux);
        const uint64_t rel_req = ((uint64_t)adv->committed_mlux * (uint64_t)adv->cfg.fall_hyst_pct) / 100ULL;
        const uint64_t req     = (rel_req > (uint64_t)adv->cfg.min_lux_delta_mlux)
                                     ? rel_req
                                     : (uint64_t)adv->cfg.min_lux_delta_mlux;
        const bool dark_drop   = (adv->filt_mlux == 0u && adv->committed_mlux > 0u);
        outside_hyst = ((delta >= req) || dark_drop) && (diff_u16 >= adv->cfg.deadband_u16);
    }

    if (!outside_hyst) {
        adv->pending_valid = false;
    } else {
        if (!adv->pending_valid || adv->pending_rising != rising) {
            adv->pending_valid    = true;
            adv->pending_rising   = rising;
            adv->pending_since_ns = timestamp_ns;
        }
        adv->pending_target_u16 = candidate_u16;

        const uint64_t req_dwell_ns = (uint64_t)(rising ? adv->cfg.rise_dwell_ms : adv->cfg.fall_dwell_ms) * 1000000ULL;
        if (timestamp_ns - adv->pending_since_ns >= req_dwell_ns) {
            target_changed      = (candidate_u16 != adv->target_u16);
            adv->target_u16     = candidate_u16;
            adv->committed_mlux = adv->filt_mlux;
            adv->pending_valid  = false;
            if (target_changed) {
                adv->target_updates++;
            }
        }
    }

    if (out_res) {
        out_res->filtered_mlux  = adv->filt_mlux;
        out_res->filtered_lux   = adv->filt_mlux / 1000u;
        out_res->target_u16     = adv->target_u16;
        out_res->target_changed = target_changed;
        out_res->suspended      = false;
    }
    return LIUQIN_SLPI_OK;
}

void liuqin_als_set_enabled(LiuqinAlsAdvisor *adv, bool enabled)
{
    if (!adv || !adv->initialized) {
        return;
    }
    adv->enabled = enabled;
    if (!enabled) {
        adv->pending_valid = false;
    }
}

void liuqin_als_set_lid_closed(LiuqinAlsAdvisor *adv, bool closed)
{
    if (!adv || !adv->initialized) {
        return;
    }
    if (closed) {
        adv->lid_closed    = true;
        adv->pending_valid = false;
    } else if (adv->lid_closed) {
        adv->lid_closed    = false;
        adv->seeded        = false;
        adv->pending_valid = false;
    }
}

bool liuqin_als_set_user_bias(LiuqinAlsAdvisor *adv, int32_t bias_u16, uint16_t *out_target_u16)
{
    if (!adv || !adv->initialized) {
        return false;
    }
    if (bias_u16 < -65535) bias_u16 = -65535;
    if (bias_u16 >  65535) bias_u16 =  65535;
    adv->user_bias_u16 = bias_u16;
    const uint16_t base = liuqin_als_lux_to_brightness_u16(adv->seeded ? adv->filt_mlux : 150000u);
    const uint16_t next = apply_als_bias_and_clamp(adv, base);
    const bool changed  = (next != adv->target_u16);
    adv->target_u16     = next;
    adv->pending_valid  = false;
    if (changed) {
        adv->target_updates++;
    }
    if (out_target_u16) {
        *out_target_u16 = next;
    }
    return changed;
}
