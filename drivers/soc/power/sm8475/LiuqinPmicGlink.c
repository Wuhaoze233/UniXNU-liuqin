/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Qualcomm SM8475 (Xiaomi Pad 6 Pro, liuqin) PMIC GLINK BATTMGR protocol codec.
 *
 * Pure C11, zero dynamic allocation, explicit little-endian wire encoding/decoding
 * with strict bounds, length, and arithmetic overflow validation.
 */
#include "LiuqinPmicGlink.h"

#include <string.h>

/* Explicit little-endian helpers (no unaligned pointer casts or host-endian assumptions). */
static inline void put_le32(uint8_t *dst, uint32_t v)
{
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8) & 0xFFu);
    dst[2] = (uint8_t)((v >> 16) & 0xFFu);
    dst[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline uint32_t get_le32(const uint8_t *src)
{
    return ((uint32_t)src[0]) |
           ((uint32_t)src[1] << 8) |
           ((uint32_t)src[2] << 16) |
           ((uint32_t)src[3] << 24);
}

static void copy_glink_string(char *dst, size_t dst_cap, const uint8_t *src, size_t wire_len)
{
    if (!dst || dst_cap == 0u) {
        return;
    }
    memset(dst, 0, dst_cap);
    if (!src || wire_len == 0u) {
        return;
    }

    /* Handle optional Pascal-style length-prefixed strings (matches qcom_battmgr.c). */
    const uint8_t first = src[0];
    if (first > 0u && (size_t)first < wire_len) {
        size_t actual = 0u;
        while (actual < wire_len - 1u && src[1u + actual] != 0u) {
            actual++;
        }
        if (actual == (size_t)first) {
            size_t n = actual < (dst_cap - 1u) ? actual : (dst_cap - 1u);
            memcpy(dst, src + 1u, n);
            dst[n] = '\0';
            return;
        }
    }

    size_t max_copy = wire_len < (dst_cap - 1u) ? wire_len : (dst_cap - 1u);
    size_t n = 0u;
    while (n < max_copy && src[n] != 0u) {
        dst[n] = (char)src[n];
        n++;
    }
    dst[n] = '\0';
}

static int32_t clamp_i64_to_i32(int64_t v)
{
    if (v > (int64_t)INT32_MAX) {
        return INT32_MAX;
    }
    if (v < (int64_t)INT32_MIN) {
        return INT32_MIN;
    }
    return (int32_t)v;
}

static uint32_t clamp_u64_to_u32(uint64_t v)
{
    return v > (uint64_t)UINT32_MAX ? UINT32_MAX : (uint32_t)v;
}

void liuqin_pmic_state_init(LiuqinPmicBatteryState *st)
{
    if (!st) {
        return;
    }
    memset(st, 0, sizeof(*st));
    st->v2_chg_ctrl_lim_max = LIUQIN_CHG_CTRL_LIM_MAX_DEFAULT;
}

int liuqin_pmic_set_charge_limit_cap(LiuqinPmicBatteryState *st, uint32_t limit_pct)
{
    if (!st) {
        return LIUQIN_PMIC_ERR_NULL;
    }
    if (limit_pct != LIUQIN_CHARGE_LIMIT_OFF_PCT &&
        (limit_pct < LIUQIN_CHARGE_LIMIT_MIN_PCT || limit_pct > LIUQIN_CHARGE_LIMIT_MAX_PCT)) {
        return LIUQIN_PMIC_ERR_OUT_OF_RANGE;
    }
    st->charge_limit_pct = limit_pct;
    return LIUQIN_PMIC_OK;
}

bool liuqin_pmic_deci_kelvin_to_deci_c(uint32_t deci_k, int32_t *out_deci_c)
{
    /* Valid battery temperature range: -40.0 C (233.2 K) .. +90.0 C (363.2 K). */
    if (!out_deci_c || deci_k < 2332u || deci_k > 3632u) {
        return false;
    }
    *out_deci_c = (int32_t)deci_k - 2732;
    return true;
}

bool liuqin_pmic_centi_c_to_deci_c(int32_t centi_c, int32_t *out_deci_c)
{
    /* Valid battery temperature range: -40.00 C .. +90.00 C. */
    if (!out_deci_c || centi_c < -4000 || centi_c > 9000) {
        return false;
    }
    if (centi_c >= 0) {
        *out_deci_c = (centi_c + 5) / 10;
    } else {
        *out_deci_c = (centi_c - 5) / 10;
    }
    return true;
}

uint32_t liuqin_pmic_sm8475_fw_prop(uint32_t sm8350_prop)
{
    /* SM8475 inserts BATT_CONSTANT_CHARGE_CURRENT (12) before BATT_TEMP (13). */
    return sm8350_prop >= 12u ? (sm8350_prop + 1u) : sm8350_prop;
}

uint32_t liuqin_pmic_sm8475_host_prop(uint32_t sm8475_fw_prop)
{
    return sm8475_fw_prop > 12u ? (sm8475_fw_prop - 1u) : sm8475_fw_prop;
}

uint32_t liuqin_pmic_adapter_family_code(uint32_t usb_adap_type, uint32_t watts)
{
    switch (usb_adap_type) {
    case LIUQIN_USB_ADAP_SDP:
        return LIUQIN_IOPS_FAMILY_USB_HOST;
    case LIUQIN_USB_ADAP_DCP:
    case LIUQIN_USB_ADAP_HVDCP:
    case LIUQIN_USB_ADAP_HVDCP_3:
    case LIUQIN_USB_ADAP_HVDCP_3P5:
    case LIUQIN_USB_ADAP_HVDCP_3_CLASSB:
        return LIUQIN_IOPS_FAMILY_USB_DCP;
    case LIUQIN_USB_ADAP_CDP:
        return LIUQIN_IOPS_FAMILY_USB_CDP;
    case LIUQIN_USB_ADAP_TYPE_C:
        return LIUQIN_IOPS_FAMILY_USBC_TYPEC;
    case LIUQIN_USB_ADAP_PD:
    case LIUQIN_USB_ADAP_PD_DRP:
    case LIUQIN_USB_ADAP_PD_PPS:
        return watts >= 45u ? LIUQIN_IOPS_FAMILY_USBC_BRICK : LIUQIN_IOPS_FAMILY_USBC_PD;
    default:
        return LIUQIN_IOPS_FAMILY_USB_UNKNOWN;
    }
}

int liuqin_pmic_encode_hdr(uint8_t *buf, size_t cap, uint32_t owner, uint32_t type, uint32_t opcode)
{
    if (!buf) {
        return LIUQIN_PMIC_ERR_NULL;
    }
    if (cap < LIUQIN_PMIC_GLINK_HDR_SIZE) {
        return LIUQIN_PMIC_ERR_BUF_TOO_SMALL;
    }
    put_le32(buf + 0u, owner);
    put_le32(buf + 4u, type);
    put_le32(buf + 8u, opcode);
    return LIUQIN_PMIC_OK;
}

int liuqin_pmic_decode_hdr(const uint8_t *buf, size_t len, LiuqinPmicGlinkHdr *out)
{
    if (!buf || !out) {
        return LIUQIN_PMIC_ERR_NULL;
    }
    if (len < LIUQIN_PMIC_GLINK_HDR_SIZE) {
        return LIUQIN_PMIC_ERR_TRUNCATED;
    }
    out->owner = get_le32(buf + 0u);
    out->type = get_le32(buf + 4u);
    out->opcode = get_le32(buf + 8u);
    return LIUQIN_PMIC_OK;
}

int liuqin_pmic_build_enable_notify(uint8_t *buf, size_t cap, uint32_t battery_id,
                                    uint32_t low_pct, uint32_t high_pct, size_t *out_len)
{
    if (!buf || !out_len) {
        return LIUQIN_PMIC_ERR_NULL;
    }
    if (low_pct > 100u || high_pct > 100u || low_pct > high_pct) {
        return LIUQIN_PMIC_ERR_OUT_OF_RANGE;
    }
    if (cap < LIUQIN_PMIC_ENABLE_NOTIFY_SIZE) {
        return LIUQIN_PMIC_ERR_BUF_TOO_SMALL;
    }
    (void)liuqin_pmic_encode_hdr(buf, cap, LIUQIN_PMIC_GLINK_OWNER_BATTMGR,
                                 LIUQIN_PMIC_GLINK_TYPE_REQ_RESP,
                                 LIUQIN_BATTMGR_OP_REQUEST_NOTIFICATION);
    put_le32(buf + 12u, battery_id);
    put_le32(buf + 16u, 0u); /* power_state */
    put_le32(buf + 20u, low_pct);
    put_le32(buf + 24u, high_pct);
    *out_len = LIUQIN_PMIC_ENABLE_NOTIFY_SIZE;
    return LIUQIN_PMIC_OK;
}

static int build_update_req(uint8_t *buf, size_t cap, uint32_t opcode,
                            uint32_t battery_id, size_t *out_len)
{
    if (!buf || !out_len) {
        return LIUQIN_PMIC_ERR_NULL;
    }
    if (cap < LIUQIN_PMIC_REQ_UPDATE_SIZE) {
        return LIUQIN_PMIC_ERR_BUF_TOO_SMALL;
    }
    (void)liuqin_pmic_encode_hdr(buf, cap, LIUQIN_PMIC_GLINK_OWNER_BATTMGR,
                                 LIUQIN_PMIC_GLINK_TYPE_REQ_RESP, opcode);
    put_le32(buf + 12u, battery_id);
    *out_len = LIUQIN_PMIC_REQ_UPDATE_SIZE;
    return LIUQIN_PMIC_OK;
}

int liuqin_pmic_build_bat_info_req(uint8_t *buf, size_t cap, uint32_t battery_id, size_t *out_len)
{
    return build_update_req(buf, cap, LIUQIN_BATTMGR_OP_BAT_INFO, battery_id, out_len);
}

int liuqin_pmic_build_bat_status_req(uint8_t *buf, size_t cap, uint32_t battery_id, size_t *out_len)
{
    return build_update_req(buf, cap, LIUQIN_BATTMGR_OP_BAT_STATUS, battery_id, out_len);
}

int liuqin_pmic_build_time_req(uint8_t *buf, size_t cap, uint32_t opcode,
                               uint32_t battery_id, uint32_t param, size_t *out_len)
{
    if (!buf || !out_len) {
        return LIUQIN_PMIC_ERR_NULL;
    }
    if (opcode != LIUQIN_BATTMGR_OP_BAT_DISCHARGE_TIME &&
        opcode != LIUQIN_BATTMGR_OP_BAT_CHARGE_TIME) {
        return LIUQIN_PMIC_ERR_BAD_OPCODE;
    }
    if (opcode == LIUQIN_BATTMGR_OP_BAT_CHARGE_TIME && param > 100u) {
        return LIUQIN_PMIC_ERR_OUT_OF_RANGE;
    }
    if (cap < LIUQIN_PMIC_PROP_MSG_SIZE) {
        return LIUQIN_PMIC_ERR_BUF_TOO_SMALL;
    }
    (void)liuqin_pmic_encode_hdr(buf, cap, LIUQIN_PMIC_GLINK_OWNER_BATTMGR,
                                 LIUQIN_PMIC_GLINK_TYPE_REQ_RESP, opcode);
    put_le32(buf + 12u, battery_id);
    put_le32(buf + 16u, param);
    put_le32(buf + 20u, 0u);
    *out_len = LIUQIN_PMIC_PROP_MSG_SIZE;
    return LIUQIN_PMIC_OK;
}

int liuqin_pmic_build_prop_get(uint8_t *buf, size_t cap, uint32_t opcode,
                               uint32_t battery_id, uint32_t property, size_t *out_len)
{
    if (!buf || !out_len) {
        return LIUQIN_PMIC_ERR_NULL;
    }
    if (opcode != LIUQIN_BATTMGR_OP_BAT_PROPERTY_GET &&
        opcode != LIUQIN_BATTMGR_OP_USB_PROPERTY_GET &&
        opcode != LIUQIN_BATTMGR_OP_WLS_PROPERTY_GET &&
        opcode != LIUQIN_BATTMGR_OP_XM_PROPERTY_GET) {
        return LIUQIN_PMIC_ERR_BAD_OPCODE;
    }
    if (cap < LIUQIN_PMIC_PROP_MSG_SIZE) {
        return LIUQIN_PMIC_ERR_BUF_TOO_SMALL;
    }
    (void)liuqin_pmic_encode_hdr(buf, cap, LIUQIN_PMIC_GLINK_OWNER_BATTMGR,
                                 LIUQIN_PMIC_GLINK_TYPE_REQ_RESP, opcode);
    put_le32(buf + 12u, battery_id);
    put_le32(buf + 16u, property);
    put_le32(buf + 20u, 0u);
    *out_len = LIUQIN_PMIC_PROP_MSG_SIZE;
    return LIUQIN_PMIC_OK;
}

int liuqin_pmic_build_prop_set(uint8_t *buf, size_t cap, uint32_t opcode,
                               uint32_t battery_id, uint32_t property, uint32_t value,
                               size_t *out_len)
{
    if (!buf || !out_len) {
        return LIUQIN_PMIC_ERR_NULL;
    }
    if (opcode != LIUQIN_BATTMGR_OP_BAT_PROPERTY_SET &&
        opcode != LIUQIN_BATTMGR_OP_USB_PROPERTY_SET &&
        opcode != LIUQIN_BATTMGR_OP_WLS_PROPERTY_SET &&
        opcode != LIUQIN_BATTMGR_OP_XM_PROPERTY_SET) {
        return LIUQIN_PMIC_ERR_BAD_OPCODE;
    }
    if (cap < LIUQIN_PMIC_PROP_MSG_SIZE) {
        return LIUQIN_PMIC_ERR_BUF_TOO_SMALL;
    }
    (void)liuqin_pmic_encode_hdr(buf, cap, LIUQIN_PMIC_GLINK_OWNER_BATTMGR,
                                 LIUQIN_PMIC_GLINK_TYPE_REQ_RESP, opcode);
    put_le32(buf + 12u, battery_id);
    put_le32(buf + 16u, property);
    put_le32(buf + 20u, value);
    *out_len = LIUQIN_PMIC_PROP_MSG_SIZE;
    return LIUQIN_PMIC_OK;
}

int liuqin_pmic_build_chg_ctrl_limit_req(uint8_t *buf, size_t cap, uint32_t level,
                                         uint32_t max_level, size_t *out_len)
{
    uint32_t limit = max_level > 0u ? max_level : LIUQIN_CHG_CTRL_LIM_MAX_DEFAULT;
    if (limit > LIUQIN_CHG_CTRL_LIM_MAX_DEFAULT) {
        limit = LIUQIN_CHG_CTRL_LIM_MAX_DEFAULT;
    }
    if (level > limit) {
        return LIUQIN_PMIC_ERR_OUT_OF_RANGE;
    }
    return liuqin_pmic_build_prop_set(buf, cap, LIUQIN_BATTMGR_OP_BAT_PROPERTY_SET,
                                      0u, LIUQIN_BATT_PROP_CHG_CTRL_LIM, level, out_len);
}

int liuqin_pmic_build_fcc_req(uint8_t *buf, size_t cap, uint32_t fcc_ua, size_t *out_len)
{
    if (fcc_ua < LIUQIN_FCC_MIN_UA || fcc_ua > LIUQIN_FCC_MAX_UA) {
        return LIUQIN_PMIC_ERR_OUT_OF_RANGE;
    }
    return liuqin_pmic_build_prop_set(buf, cap, LIUQIN_BATTMGR_OP_BAT_PROPERTY_SET,
                                      0u, LIUQIN_BATT_PROP_CONST_CHG_CURR, fcc_ua, out_len);
}

int liuqin_pmic_build_usb_icl_req(uint8_t *buf, size_t cap, uint32_t icl_ua, size_t *out_len)
{
    if (icl_ua < 100000u || icl_ua > LIUQIN_ICL_MAX_UA) {
        return LIUQIN_PMIC_ERR_OUT_OF_RANGE;
    }
    return liuqin_pmic_build_prop_set(buf, cap, LIUQIN_BATTMGR_OP_USB_PROPERTY_SET,
                                      0u, LIUQIN_USB_PROP_INPUT_CURR_LIMIT, icl_ua, out_len);
}

static int parse_notification(LiuqinPmicBatteryState *st, const uint8_t *buf, size_t len,
                              LiuqinPmicParsedEvent *evt)
{
    if (evt->hdr.type != LIUQIN_PMIC_GLINK_TYPE_NOTIFY) {
        return LIUQIN_PMIC_ERR_BAD_TYPE;
    }
    if (len != LIUQIN_PMIC_NOTIF_SIZE) {
        return LIUQIN_PMIC_ERR_BAD_LENGTH;
    }
    const uint32_t notif = get_le32(buf + 12u);
    switch (notif) {
    case LIUQIN_BATTMGR_NOTIF_BAT_PROPERTY:
    case LIUQIN_BATTMGR_NOTIF_USB_PROPERTY:
    case LIUQIN_BATTMGR_NOTIF_WLS_PROPERTY:
    case LIUQIN_BATTMGR_NOTIF_XM_PROPERTY:
    case LIUQIN_BATTMGR_NOTIF_BAT_STATUS:
    case LIUQIN_BATTMGR_NOTIF_BAT_INFO:
        break;
    default:
        return LIUQIN_PMIC_ERR_UNKNOWN_NOTIF;
    }
    if (notif == LIUQIN_BATTMGR_NOTIF_BAT_INFO) {
        st->valid_mask &= ~LIUQIN_BAT_VALID_V1_INFO;
    }
    st->notifications++;
    st->last_notification = notif;
    evt->kind = LIUQIN_PMIC_EVT_NOTIFICATION;
    evt->property_or_notif = notif;
    evt->raw_value = notif;
    return LIUQIN_PMIC_OK;
}

static int parse_v1_info(LiuqinPmicBatteryState *st, const uint8_t *buf, size_t len,
                         LiuqinPmicParsedEvent *evt)
{
    if (evt->hdr.type != LIUQIN_PMIC_GLINK_TYPE_REQ_RESP) {
        return LIUQIN_PMIC_ERR_BAD_TYPE;
    }
    if (len != LIUQIN_PMIC_V1_INFO_SIZE && len != LIUQIN_PMIC_V1_INFO_SIZE_EXT) {
        return LIUQIN_PMIC_ERR_BAD_LENGTH;
    }
    const uint8_t *p = buf + LIUQIN_PMIC_GLINK_HDR_SIZE;
    const uint32_t unit = get_le32(p + 0u);
    if (unit != LIUQIN_V1_UNIT_MWH && unit != LIUQIN_V1_UNIT_MAH) {
        return LIUQIN_PMIC_ERR_MALFORMED;
    }
    st->v1_power_unit = unit;
    st->v1_design_cap = get_le32(p + 4u);
    st->v1_last_full_cap = get_le32(p + 8u);
    st->v1_design_voltage_mv = get_le32(p + 16u);
    st->v2_cycle_count = get_le32(p + 28u);
    copy_glink_string(st->model_number, sizeof(st->model_number), p + 68u, LIUQIN_PMIC_STRING_LEN);
    copy_glink_string(st->serial_number, sizeof(st->serial_number), p + 196u, LIUQIN_PMIC_STRING_LEN);
    copy_glink_string(st->chemistry, sizeof(st->chemistry), p + 580u, LIUQIN_PMIC_CHEM_LEN);

    st->valid_mask |= LIUQIN_BAT_VALID_V1_INFO | LIUQIN_BAT_VALID_CYCLES;
    evt->kind = LIUQIN_PMIC_EVT_V1_INFO;
    evt->raw_value = st->v1_last_full_cap;
    return LIUQIN_PMIC_OK;
}

static int parse_v1_status(LiuqinPmicBatteryState *st, const uint8_t *buf, size_t len,
                           LiuqinPmicParsedEvent *evt)
{
    if (evt->hdr.type != LIUQIN_PMIC_GLINK_TYPE_REQ_RESP) {
        return LIUQIN_PMIC_ERR_BAD_TYPE;
    }
    if (len != LIUQIN_PMIC_V1_STATUS_SIZE) {
        return LIUQIN_PMIC_ERR_BAD_LENGTH;
    }
    const uint8_t *p = buf + LIUQIN_PMIC_GLINK_HDR_SIZE;
    const uint32_t bat_state = get_le32(p + 0u);
    const uint32_t capacity = get_le32(p + 4u);
    const uint32_t rate = get_le32(p + 8u);
    const uint32_t voltage_mv = get_le32(p + 12u);
    const uint32_t pwr_state = get_le32(p + 16u);
    const uint32_t chg_source = get_le32(p + 20u);
    const uint32_t temp_dk = get_le32(p + 24u);

    /* Reject mutually exclusive charging + discharging bits or unknown source enum. */
    if ((bat_state & (LIUQIN_V1_BAT_STATE_DISCHARGING | LIUQIN_V1_BAT_STATE_CHARGING)) ==
        (LIUQIN_V1_BAT_STATE_DISCHARGING | LIUQIN_V1_BAT_STATE_CHARGING)) {
        return LIUQIN_PMIC_ERR_MALFORMED;
    }
    if ((pwr_state & (LIUQIN_V1_PWR_STATE_DISCHARGING | LIUQIN_V1_PWR_STATE_CHARGING)) ==
        (LIUQIN_V1_PWR_STATE_DISCHARGING | LIUQIN_V1_PWR_STATE_CHARGING)) {
        return LIUQIN_PMIC_ERR_MALFORMED;
    }
    if (chg_source > LIUQIN_V1_CHG_SRC_WIRELESS) {
        return LIUQIN_PMIC_ERR_MALFORMED;
    }

    st->v1_battery_state = bat_state;
    st->v1_capacity = capacity;
    st->v1_rate = rate;
    st->v1_battery_voltage_mv = voltage_mv;
    st->v1_power_state = pwr_state;
    st->v1_charging_source = chg_source;
    st->v1_temp_deci_k = temp_dk;
    st->valid_mask |= LIUQIN_BAT_VALID_V1_STATUS;

    evt->kind = LIUQIN_PMIC_EVT_V1_STATUS;
    evt->raw_value = capacity;
    return LIUQIN_PMIC_OK;
}

static int parse_v2_bat_prop_get(LiuqinPmicBatteryState *st, const uint8_t *buf, size_t len,
                                 LiuqinPmicParsedEvent *evt)
{
    if (evt->hdr.type != LIUQIN_PMIC_GLINK_TYPE_REQ_RESP) {
        return LIUQIN_PMIC_ERR_BAD_TYPE;
    }
    if (len < LIUQIN_PMIC_GLINK_HDR_SIZE + 4u) {
        return LIUQIN_PMIC_ERR_TRUNCATED;
    }
    const uint32_t prop = get_le32(buf + 12u);
    evt->kind = LIUQIN_PMIC_EVT_V2_BAT_PROP;
    evt->property_or_notif = prop;

    if (prop == LIUQIN_BATT_PROP_MODEL_NAME) {
        if (len != LIUQIN_PMIC_STR_RESP_SIZE) {
            return LIUQIN_PMIC_ERR_BAD_LENGTH;
        }
        copy_glink_string(st->model_number, sizeof(st->model_number), buf + 16u, LIUQIN_PMIC_STRING_LEN);
        return LIUQIN_PMIC_OK;
    }

    if (len != LIUQIN_PMIC_PROP_MSG_SIZE) {
        return LIUQIN_PMIC_ERR_BAD_LENGTH;
    }
    const uint32_t value = get_le32(buf + 16u);
    const int32_t result = (int32_t)get_le32(buf + 20u);
    evt->raw_value = value;
    evt->fw_result = result;
    if (result != 0) {
        st->fw_errors++;
        return LIUQIN_PMIC_ERR_FW_RESULT;
    }

    switch (prop) {
    case LIUQIN_BATT_PROP_STATUS:
        st->v2_status = value;
        st->valid_mask |= LIUQIN_BAT_VALID_STATUS;
        break;
    case LIUQIN_BATT_PROP_HEALTH:
        st->v2_health = value;
        st->valid_mask |= LIUQIN_BAT_VALID_HEALTH;
        break;
    case LIUQIN_BATT_PROP_PRESENT:
        st->v2_present = value;
        st->valid_mask |= LIUQIN_BAT_VALID_PRESENT;
        break;
    case LIUQIN_BATT_PROP_CAPACITY:
        st->v2_capacity_centi_pct = value;
        st->valid_mask |= LIUQIN_BAT_VALID_CAPACITY;
        break;
    case LIUQIN_BATT_PROP_SOH:
        st->v2_soh_pct = value;
        st->valid_mask |= LIUQIN_BAT_VALID_SOH;
        break;
    case LIUQIN_BATT_PROP_VOLT_NOW:
        st->v2_voltage_uv = value;
        st->valid_mask |= LIUQIN_BAT_VALID_VOLTAGE;
        break;
    case LIUQIN_BATT_PROP_CURR_NOW:
        st->v2_current_ua = (int32_t)value;
        st->valid_mask |= LIUQIN_BAT_VALID_CURRENT;
        break;
    case LIUQIN_BATT_PROP_CHG_CTRL_LIM:
        st->v2_chg_ctrl_lim = value;
        st->valid_mask |= LIUQIN_BAT_VALID_CHG_CTRL_LIM;
        break;
    case LIUQIN_BATT_PROP_CHG_CTRL_LIM_MAX:
        if (value >= 1u && value <= 31u) {
            st->v2_chg_ctrl_lim_max = value;
        }
        break;
    case LIUQIN_BATT_PROP_TEMP:
        st->v2_temp_centi_c = (int32_t)value;
        st->valid_mask |= LIUQIN_BAT_VALID_TEMP;
        break;
    case LIUQIN_BATT_PROP_CHG_COUNTER:
        st->v2_chg_counter = value;
        st->valid_mask |= LIUQIN_BAT_VALID_CHG_COUNTER;
        break;
    case LIUQIN_BATT_PROP_CYCLE_COUNT:
        st->v2_cycle_count = value;
        st->valid_mask |= LIUQIN_BAT_VALID_CYCLES;
        break;
    case LIUQIN_BATT_PROP_CHG_FULL_DESIGN:
        st->v2_design_uah = value;
        st->valid_mask |= LIUQIN_BAT_VALID_DESIGN;
        break;
    case LIUQIN_BATT_PROP_CHG_FULL:
        st->v2_full_uah = value;
        st->valid_mask |= LIUQIN_BAT_VALID_FULL;
        break;
    case LIUQIN_BATT_PROP_TTF_AVG:
        st->v2_ttf_sec = value;
        st->valid_mask |= LIUQIN_BAT_VALID_TTF;
        break;
    case LIUQIN_BATT_PROP_TTE_AVG:
        st->v2_tte_sec = value;
        st->valid_mask |= LIUQIN_BAT_VALID_TTE;
        break;
    case LIUQIN_BATT_PROP_POWER_NOW:
        st->v2_power_uw = (int32_t)value;
        st->valid_mask |= LIUQIN_BAT_VALID_POWER_NOW;
        break;
    default:
        break;
    }
    return LIUQIN_PMIC_OK;
}

static int parse_v2_usb_prop_get(LiuqinPmicBatteryState *st, const uint8_t *buf, size_t len,
                                 LiuqinPmicParsedEvent *evt)
{
    if (evt->hdr.type != LIUQIN_PMIC_GLINK_TYPE_REQ_RESP) {
        return LIUQIN_PMIC_ERR_BAD_TYPE;
    }
    if (len != LIUQIN_PMIC_PROP_MSG_SIZE) {
        return LIUQIN_PMIC_ERR_BAD_LENGTH;
    }
    const uint32_t prop = get_le32(buf + 12u);
    const uint32_t value = get_le32(buf + 16u);
    const int32_t result = (int32_t)get_le32(buf + 20u);
    evt->kind = LIUQIN_PMIC_EVT_V2_USB_PROP;
    evt->property_or_notif = prop;
    evt->raw_value = value;
    evt->fw_result = result;
    if (result != 0) {
        st->fw_errors++;
        return LIUQIN_PMIC_ERR_FW_RESULT;
    }

    switch (prop) {
    case LIUQIN_USB_PROP_ONLINE:
        st->usb_online = value;
        st->valid_mask |= LIUQIN_BAT_VALID_USB_ONLINE;
        break;
    case LIUQIN_USB_PROP_VOLT_NOW:
        st->usb_voltage_uv = value;
        st->valid_mask |= LIUQIN_BAT_VALID_USB_VOLT;
        break;
    case LIUQIN_USB_PROP_CURR_NOW:
        st->usb_current_ua = value;
        st->valid_mask |= LIUQIN_BAT_VALID_USB_CURR;
        break;
    case LIUQIN_USB_PROP_CURR_MAX:
        st->usb_current_max_ua = value;
        st->valid_mask |= LIUQIN_BAT_VALID_USB_CURR_MAX;
        break;
    case LIUQIN_USB_PROP_TYPE:
    case LIUQIN_USB_PROP_ADAP_TYPE:
    case LIUQIN_USB_PROP_REAL_TYPE:
        st->usb_adap_type = value;
        st->valid_mask |= LIUQIN_BAT_VALID_USB_ADAP;
        break;
    default:
        break;
    }
    return LIUQIN_PMIC_OK;
}

static int parse_v2_xm_prop_get(LiuqinPmicBatteryState *st, const uint8_t *buf, size_t len,
                                LiuqinPmicParsedEvent *evt)
{
    if (evt->hdr.type != LIUQIN_PMIC_GLINK_TYPE_REQ_RESP) {
        return LIUQIN_PMIC_ERR_BAD_TYPE;
    }
    if (len != LIUQIN_PMIC_PROP_MSG_SIZE) {
        return LIUQIN_PMIC_ERR_BAD_LENGTH;
    }
    const uint32_t prop = get_le32(buf + 12u);
    const uint32_t value = get_le32(buf + 16u);
    const int32_t result = (int32_t)get_le32(buf + 20u);
    evt->kind = LIUQIN_PMIC_EVT_V2_XM_PROP;
    evt->property_or_notif = prop;
    evt->raw_value = value;
    evt->fw_result = result;
    if (result != 0) {
        st->fw_errors++;
        return LIUQIN_PMIC_ERR_FW_RESULT;
    }

    switch (prop) {
    case LIUQIN_XM_PROP_POWER_MAX:
        st->xm_power_max_w = value;
        st->valid_mask |= LIUQIN_BAT_VALID_XM_POWER_MAX;
        break;
    case LIUQIN_XM_PROP_FASTCHG_MODE:
        st->xm_fastchg_mode = value;
        st->valid_mask |= LIUQIN_BAT_VALID_XM_FASTCHG;
        break;
    case LIUQIN_XM_PROP_PD_VERIFIED:
        st->xm_pd_verified = value;
        break;
    case LIUQIN_XM_PROP_REAL_TYPE:
        st->usb_adap_type = value;
        st->valid_mask |= LIUQIN_BAT_VALID_USB_ADAP;
        break;
    default:
        break;
    }
    return LIUQIN_PMIC_OK;
}

static int parse_prop_set_ack(LiuqinPmicBatteryState *st, const uint8_t *buf, size_t len,
                              LiuqinPmicEventKind kind, LiuqinPmicParsedEvent *evt)
{
    if (evt->hdr.type != LIUQIN_PMIC_GLINK_TYPE_REQ_RESP) {
        return LIUQIN_PMIC_ERR_BAD_TYPE;
    }
    if (len != LIUQIN_PMIC_PROP_MSG_SIZE) {
        return LIUQIN_PMIC_ERR_BAD_LENGTH;
    }
    const uint32_t prop = get_le32(buf + 12u);
    const uint32_t value = get_le32(buf + 16u);
    const int32_t result = (int32_t)get_le32(buf + 20u);
    evt->kind = kind;
    evt->property_or_notif = prop;
    evt->raw_value = value;
    evt->fw_result = result;
    if (result != 0) {
        st->fw_errors++;
        return LIUQIN_PMIC_ERR_FW_RESULT;
    }
    if (kind == LIUQIN_PMIC_EVT_V2_BAT_PROP_SET_ACK && prop == LIUQIN_BATT_PROP_CHG_CTRL_LIM) {
        st->v2_chg_ctrl_lim = value;
        st->valid_mask |= LIUQIN_BAT_VALID_CHG_CTRL_LIM;
    }
    return LIUQIN_PMIC_OK;
}

int liuqin_pmic_parse_message(LiuqinPmicBatteryState *st, const uint8_t *buf, size_t len,
                              LiuqinPmicParsedEvent *event_out)
{
    if (!st || !buf) {
        return LIUQIN_PMIC_ERR_NULL;
    }
    LiuqinPmicParsedEvent local_evt;
    memset(&local_evt, 0, sizeof(local_evt));

    int rc = liuqin_pmic_decode_hdr(buf, len, &local_evt.hdr);
    if (rc != LIUQIN_PMIC_OK) {
        st->rx_errors++;
        if (event_out) {
            *event_out = local_evt;
        }
        return rc;
    }

    if (local_evt.hdr.owner != LIUQIN_PMIC_GLINK_OWNER_BATTMGR) {
        st->rx_errors++;
        if (event_out) {
            *event_out = local_evt;
        }
        return LIUQIN_PMIC_ERR_BAD_OWNER;
    }

    switch (local_evt.hdr.opcode) {
    case LIUQIN_BATTMGR_OP_NOTIFICATION:
        rc = parse_notification(st, buf, len, &local_evt);
        break;
    case LIUQIN_BATTMGR_OP_REQUEST_NOTIFICATION:
        if (local_evt.hdr.type != LIUQIN_PMIC_GLINK_TYPE_REQ_RESP) {
            rc = LIUQIN_PMIC_ERR_BAD_TYPE;
        } else if (len != LIUQIN_PMIC_GLINK_HDR_SIZE && len != LIUQIN_PMIC_TIME_RESP_SIZE) {
            rc = LIUQIN_PMIC_ERR_BAD_LENGTH;
        } else {
            int32_t res = (len == LIUQIN_PMIC_TIME_RESP_SIZE) ? (int32_t)get_le32(buf + 12u) : 0;
            local_evt.kind = LIUQIN_PMIC_EVT_NOTIFY_ACK;
            local_evt.fw_result = res;
            if (res != 0) {
                st->fw_errors++;
                rc = LIUQIN_PMIC_ERR_FW_RESULT;
            } else {
                st->notify_enabled = true;
                rc = LIUQIN_PMIC_OK;
            }
        }
        break;
    case LIUQIN_BATTMGR_OP_BAT_INFO:
        rc = parse_v1_info(st, buf, len, &local_evt);
        break;
    case LIUQIN_BATTMGR_OP_BAT_STATUS:
        rc = parse_v1_status(st, buf, len, &local_evt);
        break;
    case LIUQIN_BATTMGR_OP_BAT_DISCHARGE_TIME:
    case LIUQIN_BATTMGR_OP_BAT_CHARGE_TIME:
        if (local_evt.hdr.type != LIUQIN_PMIC_GLINK_TYPE_REQ_RESP) {
            rc = LIUQIN_PMIC_ERR_BAD_TYPE;
        } else if (len != LIUQIN_PMIC_TIME_RESP_SIZE) {
            rc = LIUQIN_PMIC_ERR_BAD_LENGTH;
        } else {
            const uint32_t t = get_le32(buf + 12u);
            if (local_evt.hdr.opcode == LIUQIN_BATTMGR_OP_BAT_DISCHARGE_TIME) {
                st->v2_tte_sec = t;
                st->valid_mask |= LIUQIN_BAT_VALID_TTE;
                local_evt.kind = LIUQIN_PMIC_EVT_V1_DISCHARGE_TIME;
            } else {
                st->v2_ttf_sec = t;
                st->valid_mask |= LIUQIN_BAT_VALID_TTF;
                local_evt.kind = LIUQIN_PMIC_EVT_V1_CHARGE_TIME;
            }
            local_evt.raw_value = t;
            rc = LIUQIN_PMIC_OK;
        }
        break;
    case LIUQIN_BATTMGR_OP_BAT_PROPERTY_GET:
        rc = parse_v2_bat_prop_get(st, buf, len, &local_evt);
        break;
    case LIUQIN_BATTMGR_OP_BAT_PROPERTY_SET:
        rc = parse_prop_set_ack(st, buf, len, LIUQIN_PMIC_EVT_V2_BAT_PROP_SET_ACK, &local_evt);
        break;
    case LIUQIN_BATTMGR_OP_USB_PROPERTY_GET:
        rc = parse_v2_usb_prop_get(st, buf, len, &local_evt);
        break;
    case LIUQIN_BATTMGR_OP_USB_PROPERTY_SET:
        rc = parse_prop_set_ack(st, buf, len, LIUQIN_PMIC_EVT_V2_USB_PROP_SET_ACK, &local_evt);
        break;
    case LIUQIN_BATTMGR_OP_XM_PROPERTY_GET:
        rc = parse_v2_xm_prop_get(st, buf, len, &local_evt);
        break;
    case LIUQIN_BATTMGR_OP_XM_PROPERTY_SET:
        rc = parse_prop_set_ack(st, buf, len, LIUQIN_PMIC_EVT_V2_XM_PROP_SET_ACK, &local_evt);
        break;
    default:
        rc = LIUQIN_PMIC_ERR_BAD_OPCODE;
        break;
    }

    if (rc == LIUQIN_PMIC_OK) {
        st->rx_frames++;
    } else {
        st->rx_errors++;
    }
    if (event_out) {
        *event_out = local_evt;
    }
    return rc;
}

static uint32_t mwh_to_mah(uint32_t mwh, uint32_t mv)
{
    if (mwh == 0u || mv == 0u) {
        return 0u;
    }
    uint64_t num = (uint64_t)mwh * 1000ULL + (uint64_t)(mv / 2u);
    return clamp_u64_to_u32(num / (uint64_t)mv);
}

int liuqin_pmic_build_snapshot(const LiuqinPmicBatteryState *st, LiuqinPowerSourceSnapshot *out)
{
    if (!st || !out) {
        return LIUQIN_PMIC_ERR_NULL;
    }
    memset(out, 0, sizeof(*out));
    out->time_to_empty_min = -1;
    out->time_to_full_min = -1;
    out->charge_limit_pct = st->charge_limit_pct;
    out->chg_ctrl_level = st->v2_chg_ctrl_lim;

    const uint32_t m = st->valid_mask;
    const bool has_v1_info = (m & LIUQIN_BAT_VALID_V1_INFO) != 0u;
    const bool has_v1_status = (m & LIUQIN_BAT_VALID_V1_STATUS) != 0u;

    /* Presence */
    if ((m & LIUQIN_BAT_VALID_PRESENT) != 0u) {
        out->present = st->v2_present != 0u;
    } else if (has_v1_info || has_v1_status || (m & LIUQIN_BAT_VALID_CAPACITY) != 0u) {
        out->present = true;
    }

    /* Voltage (mV) */
    if ((m & LIUQIN_BAT_VALID_VOLTAGE) != 0u) {
        out->voltage_mv = (st->v2_voltage_uv + 500u) / 1000u;
    } else if (has_v1_status) {
        out->voltage_mv = st->v1_battery_voltage_mv;
    }

    const uint32_t ref_mv = (has_v1_info && st->v1_design_voltage_mv > 0u)
                                ? st->v1_design_voltage_mv
                                : (out->voltage_mv > 0u ? out->voltage_mv : LIUQIN_BATTERY_DESIGN_MV);

    /* Capacities (mAh) */
    if ((m & LIUQIN_BAT_VALID_DESIGN) != 0u) {
        out->design_capacity_mah = st->v2_design_uah / 1000u;
    } else if (has_v1_info) {
        out->design_capacity_mah = (st->v1_power_unit == LIUQIN_V1_UNIT_MWH)
                                       ? mwh_to_mah(st->v1_design_cap, ref_mv)
                                       : st->v1_design_cap;
    }

    if ((m & LIUQIN_BAT_VALID_FULL) != 0u) {
        out->full_charge_capacity_mah = st->v2_full_uah / 1000u;
    } else if (has_v1_info) {
        out->full_charge_capacity_mah = (st->v1_power_unit == LIUQIN_V1_UNIT_MWH)
                                            ? mwh_to_mah(st->v1_last_full_cap, ref_mv)
                                            : st->v1_last_full_cap;
    }

    if ((m & LIUQIN_BAT_VALID_CHG_COUNTER) != 0u) {
        /* Xiaomi SM8475 reports charge_counter in mAh; normalize uAh (>100000) defensively. */
        out->remaining_capacity_mah = st->v2_chg_counter > 100000u
                                          ? (st->v2_chg_counter / 1000u)
                                          : st->v2_chg_counter;
    } else if (has_v1_status) {
        out->remaining_capacity_mah = (st->v1_power_unit == LIUQIN_V1_UNIT_MWH)
                                          ? mwh_to_mah(st->v1_capacity, ref_mv)
                                          : st->v1_capacity;
    }

    /* State of Charge (%) */
    if ((m & LIUQIN_BAT_VALID_CAPACITY) != 0u) {
        uint32_t pct = (st->v2_capacity_centi_pct + 50u) / 100u;
        out->soc_pct = pct > 100u ? 100u : pct;
        out->soc_known = true;
    } else if (has_v1_status && has_v1_info && st->v1_last_full_cap > 0u) {
        uint64_t pct = ((uint64_t)st->v1_capacity * 100ULL + (uint64_t)(st->v1_last_full_cap / 2u)) /
                       (uint64_t)st->v1_last_full_cap;
        out->soc_pct = pct > 100ULL ? 100u : (uint32_t)pct;
        out->soc_known = true;
    }

    /* External power connection */
    if ((m & LIUQIN_BAT_VALID_USB_ONLINE) != 0u) {
        out->external_connected = st->usb_online != 0u;
    } else if (has_v1_status) {
        out->external_connected = (st->v1_charging_source != LIUQIN_V1_CHG_SRC_NONE) ||
                                  ((st->v1_power_state & LIUQIN_V1_PWR_STATE_ONLINE) != 0u);
    }

    /* Signed current (mA, charge-positive) & power (mW, charge-positive) */
    if ((m & LIUQIN_BAT_VALID_CURRENT) != 0u) {
        int64_t chg_ua = -(int64_t)st->v2_current_ua;
        int64_t chg_ma = chg_ua >= 0 ? (chg_ua + 500) / 1000 : (chg_ua - 500) / 1000;
        out->current_ma = clamp_i64_to_i32(chg_ma);
        if ((m & LIUQIN_BAT_VALID_POWER_NOW) != 0u) {
            int64_t p_uw = -(int64_t)st->v2_power_uw;
            int64_t p_mw = p_uw >= 0 ? (p_uw + 500) / 1000 : (p_uw - 500) / 1000;
            out->power_mw = clamp_i64_to_i32(p_mw);
        } else if (out->voltage_mv > 0u) {
            int64_t p_mw = ((int64_t)out->current_ma * (int64_t)out->voltage_mv) / 1000;
            out->power_mw = clamp_i64_to_i32(p_mw);
        }
    } else if (has_v1_status) {
        const bool v1_chg = (st->v1_battery_state & LIUQIN_V1_BAT_STATE_CHARGING) != 0u;
        const bool v1_dis = (st->v1_battery_state & LIUQIN_V1_BAT_STATE_DISCHARGING) != 0u;
        int64_t sign = v1_chg ? 1 : (v1_dis ? -1 : 0);
        if (st->v1_power_unit == LIUQIN_V1_UNIT_MWH) {
            int64_t mw = sign * (int64_t)st->v1_rate;
            out->power_mw = clamp_i64_to_i32(mw);
            if (out->voltage_mv > 0u) {
                uint64_t mag_ma = ((uint64_t)st->v1_rate * 1000ULL + (uint64_t)(out->voltage_mv / 2u)) /
                                  (uint64_t)out->voltage_mv;
                out->current_ma = clamp_i64_to_i32(sign * (int64_t)mag_ma);
            }
        } else {
            int64_t ma = sign * (int64_t)st->v1_rate;
            out->current_ma = clamp_i64_to_i32(ma);
            if (out->voltage_mv > 0u) {
                int64_t mw = (ma * (int64_t)out->voltage_mv) / 1000;
                out->power_mw = clamp_i64_to_i32(mw);
            }
        }
    }

    /* Charging / Full / Discharging / Charge-limit inhibition */
    bool raw_charging = false;
    bool raw_full = false;
    bool raw_discharging = false;

    if ((m & LIUQIN_BAT_VALID_STATUS) != 0u) {
        raw_charging = (st->v2_status == LIUQIN_PSY_STATUS_CHARGING);
        raw_full = (st->v2_status == LIUQIN_PSY_STATUS_FULL);
        raw_discharging = (st->v2_status == LIUQIN_PSY_STATUS_DISCHARGING);
    } else if (has_v1_status) {
        raw_charging = (st->v1_battery_state & LIUQIN_V1_BAT_STATE_CHARGING) != 0u;
        raw_discharging = (st->v1_battery_state & LIUQIN_V1_BAT_STATE_DISCHARGING) != 0u;
        raw_full = out->external_connected && !raw_charging && !raw_discharging &&
                   out->soc_known && out->soc_pct == 100u;
    }

    out->charge_inhibited = out->external_connected && st->charge_limit_pct > 0u &&
                            out->soc_known && out->soc_pct >= st->charge_limit_pct;
    out->is_charging = out->external_connected && raw_charging && !out->charge_inhibited;
    out->fully_charged = out->external_connected && (raw_full || (out->soc_known && out->soc_pct == 100u));
    out->discharging = !out->is_charging && (raw_discharging || (!out->external_connected && out->current_ma < 0));

    /* Low-battery warn / critical */
    const bool v1_crit = has_v1_status && ((st->v1_battery_state & LIUQIN_V1_BAT_STATE_CRITICAL) != 0u ||
                                           (st->v1_power_state & LIUQIN_V1_PWR_STATE_CRITICAL) != 0u);
    out->at_warn_level = out->present && !out->external_connected && out->soc_known && out->soc_pct <= 10u;
    out->at_critical_level = out->present && !out->external_connected &&
                             (v1_crit || (out->soc_known && out->soc_pct <= 2u));

    /* Temperature (signed 0.1 degC) */
    if ((m & LIUQIN_BAT_VALID_TEMP) != 0u) {
        out->temp_valid = liuqin_pmic_centi_c_to_deci_c(st->v2_temp_centi_c, &out->temp_deci_c);
    } else if (has_v1_status) {
        out->temp_valid = liuqin_pmic_deci_kelvin_to_deci_c(st->v1_temp_deci_k, &out->temp_deci_c);
    }

    /* Cycle count & Battery health (%) */
    if ((m & LIUQIN_BAT_VALID_CYCLES) != 0u) {
        out->cycle_count = st->v2_cycle_count;
    }
    if ((m & LIUQIN_BAT_VALID_SOH) != 0u && st->v2_soh_pct >= 1u && st->v2_soh_pct <= 120u) {
        out->health_pct = st->v2_soh_pct > 100u ? 100u : st->v2_soh_pct;
    } else if (out->full_charge_capacity_mah > 0u && out->design_capacity_mah > 0u) {
        uint64_t h = ((uint64_t)out->full_charge_capacity_mah * 100ULL +
                      (uint64_t)(out->design_capacity_mah / 2u)) /
                     (uint64_t)out->design_capacity_mah;
        out->health_pct = h < 1ULL ? 1u : (h > 100ULL ? 100u : (uint32_t)h);
    }
    const bool bad_hw_health = (m & LIUQIN_BAT_VALID_HEALTH) != 0u &&
                               st->v2_health != LIUQIN_PSY_HEALTH_UNKNOWN &&
                               st->v2_health != LIUQIN_PSY_HEALTH_GOOD &&
                               st->v2_health != LIUQIN_PSY_HEALTH_WARM &&
                               st->v2_health != LIUQIN_PSY_HEALTH_COOL;
    const bool degraded_cap = out->health_pct > 0u && out->health_pct < 80u;
    out->health_good = !(bad_hw_health || degraded_cap);

    /* Time to empty / full (minutes, -1 if unknown or sentinel >= 100 h) */
    if ((m & LIUQIN_BAT_VALID_TTE) != 0u && st->v2_tte_sec > 0u && st->v2_tte_sec < 100u * 3600u) {
        out->time_to_empty_min = (int32_t)(st->v2_tte_sec / 60u);
    }
    if ((m & LIUQIN_BAT_VALID_TTF) != 0u && st->v2_ttf_sec > 0u && st->v2_ttf_sec < 100u * 3600u) {
        out->time_to_full_min = (int32_t)(st->v2_ttf_sec / 60u);
    }

    /* Adapter telemetry & 67W MiPPS / USB-PD fast charge classification */
    if (out->external_connected) {
        if ((m & LIUQIN_BAT_VALID_USB_VOLT) != 0u) {
            out->adapter_mv = (st->usb_voltage_uv + 500u) / 1000u;
        }
        if ((m & LIUQIN_BAT_VALID_USB_CURR_MAX) != 0u && st->usb_current_max_ua > 0u) {
            out->adapter_ma = (st->usb_current_max_ua + 500u) / 1000u;
        } else if ((m & LIUQIN_BAT_VALID_USB_CURR) != 0u) {
            out->adapter_ma = (st->usb_current_ua + 500u) / 1000u;
        }
        uint32_t calc_w = 0u;
        if (out->adapter_mv > 0u && out->adapter_ma > 0u) {
            calc_w = clamp_u64_to_u32(((uint64_t)out->adapter_mv * (uint64_t)out->adapter_ma + 500000ULL) /
                                      1000000ULL);
        }
        if ((m & LIUQIN_BAT_VALID_XM_POWER_MAX) != 0u && st->xm_power_max_w > 0u) {
            out->adapter_watts = st->xm_power_max_w > LIUQIN_CHARGER_MAX_WATTS
                                     ? LIUQIN_CHARGER_MAX_WATTS
                                     : st->xm_power_max_w;
        } else if (calc_w > 0u) {
            out->adapter_watts = calc_w;
        } else if (out->power_mw > 0) {
            out->adapter_watts = (uint32_t)((out->power_mw + 500) / 1000);
        }

        if ((m & LIUQIN_BAT_VALID_USB_ADAP) != 0u) {
            out->adapter_family_code = liuqin_pmic_adapter_family_code(st->usb_adap_type, out->adapter_watts);
        } else if (has_v1_status && st->v1_charging_source == LIUQIN_V1_CHG_SRC_AC) {
            out->adapter_family_code = LIUQIN_IOPS_FAMILY_AC;
        } else {
            out->adapter_family_code = LIUQIN_IOPS_FAMILY_USB_UNKNOWN;
        }

        out->fast_charging = out->is_charging &&
                             (((m & LIUQIN_BAT_VALID_XM_FASTCHG) != 0u && st->xm_fastchg_mode != 0u) ||
                              out->adapter_watts >= 18u || out->power_mw >= 18000);
    } else {
        out->adapter_family_code = LIUQIN_IOPS_FAMILY_DISCONNECTED;
    }

    return LIUQIN_PMIC_OK;
}
