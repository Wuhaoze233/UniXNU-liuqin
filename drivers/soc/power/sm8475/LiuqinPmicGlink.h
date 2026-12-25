/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Qualcomm SM8475 (Xiaomi Pad 6 Pro, liuqin) PMIC GLINK BATTMGR protocol codec.
 *
 * Pure C11, zero dynamic allocation, freestanding-compatible with both Linux
 * host toolchains and arm64e-apple-ios27.0 (-mkernel).
 *
 * Wire layout and SM8475 property indices cross-checked against:
 *   - yzddmr6/linux-sm8450-liuqin (include/linux/soc/qcom/pmic_glink.h,
 *     drivers/power/supply/qcom_battmgr.c, arch/arm64/boot/dts/qcom/sm8475-xiaomi-liuqin.dts)
 *   - UniXNU/UniXNU-sheng (package/ShengBattmgr.h, ShengBattmgr.c)
 *   - Apple XNU 12377.121.6 iokit/IOKit/pwr_mgt/IOPMPowerSource.h & IOPM.h
 */
#ifndef LIUQIN_PMIC_GLINK_H
#define LIUQIN_PMIC_GLINK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* GLINK channel published by SM8475 ADSP charger PD (sm8475-xiaomi-liuqin.dts). */
#define LIUQIN_PMIC_GLINK_CHANNEL "PMIC_RTR_ADSP_APPS"

/* PMIC GLINK header owner IDs (pmic_glink.h). */
enum {
    LIUQIN_PMIC_GLINK_OWNER_BATTMGR  = 32778u,
    LIUQIN_PMIC_GLINK_OWNER_USBC     = 32779u,
    LIUQIN_PMIC_GLINK_OWNER_USBC_PAN = 32780u,
};

/* PMIC GLINK header message types (pmic_glink.h). */
enum {
    LIUQIN_PMIC_GLINK_TYPE_REQ_RESP = 1u,
    LIUQIN_PMIC_GLINK_TYPE_NOTIFY   = 2u,
};

/* BATTMGR wire opcodes (v1 SC8280XP-style + v2 SM8350/SM8475 + Xiaomi XM). */
enum {
    LIUQIN_BATTMGR_OP_BAT_STATUS           = 0x01u,
    LIUQIN_BATTMGR_OP_REQUEST_NOTIFICATION = 0x04u,
    LIUQIN_BATTMGR_OP_NOTIFICATION         = 0x07u,
    LIUQIN_BATTMGR_OP_BAT_INFO             = 0x09u,
    LIUQIN_BATTMGR_OP_BAT_DISCHARGE_TIME   = 0x0Cu,
    LIUQIN_BATTMGR_OP_BAT_CHARGE_TIME      = 0x0Du,
    LIUQIN_BATTMGR_OP_BAT_PROPERTY_GET     = 0x30u,
    LIUQIN_BATTMGR_OP_BAT_PROPERTY_SET     = 0x31u,
    LIUQIN_BATTMGR_OP_USB_PROPERTY_GET     = 0x32u,
    LIUQIN_BATTMGR_OP_USB_PROPERTY_SET     = 0x33u,
    LIUQIN_BATTMGR_OP_WLS_PROPERTY_GET     = 0x34u,
    LIUQIN_BATTMGR_OP_WLS_PROPERTY_SET     = 0x35u,
    LIUQIN_BATTMGR_OP_XM_PROPERTY_GET      = 0x50u,
    LIUQIN_BATTMGR_OP_XM_PROPERTY_SET      = 0x51u,
};

/* BATTMGR_NOTIFICATION payload values (qcom_battmgr.c). */
enum {
    LIUQIN_BATTMGR_NOTIF_BAT_PROPERTY = 0x30u,
    LIUQIN_BATTMGR_NOTIF_USB_PROPERTY = 0x32u,
    LIUQIN_BATTMGR_NOTIF_WLS_PROPERTY = 0x34u,
    LIUQIN_BATTMGR_NOTIF_XM_PROPERTY  = 0x50u,
    LIUQIN_BATTMGR_NOTIF_BAT_STATUS   = 0x80u,
    LIUQIN_BATTMGR_NOTIF_BAT_INFO     = 0x81u,
};

/*
 * SM8475 (liuqin) BATTMGR_BAT_PROPERTY_* firmware IDs.
 * Note: SM8475 inserts BATT_CONSTANT_CHARGE_CURRENT at index 12, shifting
 * BATT_TEMP (13) and every subsequent property by +1 relative to SM8350.
 */
enum {
    LIUQIN_BATT_PROP_STATUS           = 0u,
    LIUQIN_BATT_PROP_HEALTH           = 1u,
    LIUQIN_BATT_PROP_PRESENT          = 2u,
    LIUQIN_BATT_PROP_CHG_TYPE         = 3u,
    LIUQIN_BATT_PROP_CAPACITY         = 4u,  /* 0..10000 (0.01% units) */
    LIUQIN_BATT_PROP_SOH              = 5u,  /* 1..100 (%) */
    LIUQIN_BATT_PROP_VOLT_OCV         = 6u,  /* uV */
    LIUQIN_BATT_PROP_VOLT_NOW         = 7u,  /* uV */
    LIUQIN_BATT_PROP_VOLT_MAX         = 8u,  /* uV */
    LIUQIN_BATT_PROP_CURR_NOW         = 9u,  /* uA (signed, discharge-positive) */
    LIUQIN_BATT_PROP_CHG_CTRL_LIM     = 10u, /* 0..15 cooling level on liuqin */
    LIUQIN_BATT_PROP_CHG_CTRL_LIM_MAX = 11u, /* max cooling level (15 on liuqin) */
    LIUQIN_BATT_PROP_CONST_CHG_CURR   = 12u, /* SM8475-only: constant charge current (uA) */
    LIUQIN_BATT_PROP_TEMP             = 13u, /* 0.01 degC signed */
    LIUQIN_BATT_PROP_TECHNOLOGY       = 14u,
    LIUQIN_BATT_PROP_CHG_COUNTER      = 15u, /* Xiaomi SM8475: mAh (or uAh if >100000) */
    LIUQIN_BATT_PROP_CYCLE_COUNT      = 16u,
    LIUQIN_BATT_PROP_CHG_FULL_DESIGN  = 17u, /* uAh (~8600000 on liuqin) */
    LIUQIN_BATT_PROP_CHG_FULL         = 18u, /* uAh */
    LIUQIN_BATT_PROP_MODEL_NAME       = 19u, /* 128-byte string */
    LIUQIN_BATT_PROP_TTF_AVG          = 20u, /* seconds */
    LIUQIN_BATT_PROP_TTE_AVG          = 21u, /* seconds */
    LIUQIN_BATT_PROP_RESISTANCE       = 22u,
    LIUQIN_BATT_PROP_POWER_NOW        = 23u, /* uW */
    LIUQIN_BATT_PROP_POWER_AVG        = 24u, /* uW */
};

/* BATTMGR_USB_PROPERTY_* IDs (qcom_battmgr.c). */
enum {
    LIUQIN_USB_PROP_ONLINE           = 0u,
    LIUQIN_USB_PROP_VOLT_NOW         = 1u, /* uV */
    LIUQIN_USB_PROP_VOLT_MAX         = 2u, /* uV */
    LIUQIN_USB_PROP_CURR_NOW         = 3u, /* uA */
    LIUQIN_USB_PROP_CURR_MAX         = 4u, /* uA */
    LIUQIN_USB_PROP_INPUT_CURR_LIMIT = 5u, /* uA */
    LIUQIN_USB_PROP_TYPE             = 6u,
    LIUQIN_USB_PROP_ADAP_TYPE        = 7u,
    LIUQIN_USB_PROP_MOISTURE_DET_EN  = 8u,
    LIUQIN_USB_PROP_MOISTURE_DET_STS = 9u,
    LIUQIN_USB_PROP_TEMP             = 10u,
    LIUQIN_USB_PROP_REAL_TYPE        = 11u,
};

/* SM8475 USB_ADAP_TYPE / USB_TYPE encodings (qcom_battmgr.c). */
enum {
    LIUQIN_USB_ADAP_UNKNOWN        = 0u,
    LIUQIN_USB_ADAP_SDP            = 1u,
    LIUQIN_USB_ADAP_DCP            = 2u,
    LIUQIN_USB_ADAP_CDP            = 3u,
    LIUQIN_USB_ADAP_ACA            = 4u,
    LIUQIN_USB_ADAP_TYPE_C         = 5u,
    LIUQIN_USB_ADAP_PD             = 6u,
    LIUQIN_USB_ADAP_PD_DRP         = 7u,
    LIUQIN_USB_ADAP_PD_PPS         = 8u,
    LIUQIN_USB_ADAP_HVDCP          = 0x80u,
    LIUQIN_USB_ADAP_HVDCP_3        = 0x81u,
    LIUQIN_USB_ADAP_HVDCP_3P5      = 0x82u,
    LIUQIN_USB_ADAP_HVDCP_3_CLASSB = 0x84u,
};

/* Xiaomi M81 / liuqin BATTMGR_XM_PROPERTY_* IDs (qcom_battmgr.c). */
enum {
    LIUQIN_XM_PROP_CONNECTOR_TEMP    = 2u,
    LIUQIN_XM_PROP_AUTHENTIC         = 3u,
    LIUQIN_XM_PROP_REAL_TYPE         = 6u,
    LIUQIN_XM_PROP_PD_VERIFIED       = 19u,
    LIUQIN_XM_PROP_FASTCHG_MODE      = 38u,
    LIUQIN_XM_PROP_QUICK_CHARGE_TYPE = 44u,
    LIUQIN_XM_PROP_APDO_MAX          = 45u,
    LIUQIN_XM_PROP_POWER_MAX         = 46u,  /* max adapter watts (up to 67W on liuqin) */
    LIUQIN_XM_PROP_THERMAL_TEMP      = 86u,
    LIUQIN_XM_PROP_SMART_CHG         = 0x70u,
};

/* v1 BATTMGR_BAT_STATUS bitfields & units. */
enum {
    LIUQIN_V1_UNIT_MWH = 0u,
    LIUQIN_V1_UNIT_MAH = 1u,

    LIUQIN_V1_BAT_STATE_DISCHARGING = (1u << 0),
    LIUQIN_V1_BAT_STATE_CHARGING    = (1u << 1),
    LIUQIN_V1_BAT_STATE_CRITICAL    = (1u << 2),

    LIUQIN_V1_PWR_STATE_ONLINE      = (1u << 0),
    LIUQIN_V1_PWR_STATE_DISCHARGING = (1u << 1),
    LIUQIN_V1_PWR_STATE_CHARGING    = (1u << 2),
    LIUQIN_V1_PWR_STATE_CRITICAL    = (1u << 3),

    LIUQIN_V1_CHG_SRC_NONE     = 0u,
    LIUQIN_V1_CHG_SRC_AC       = 1u,
    LIUQIN_V1_CHG_SRC_USB      = 2u,
    LIUQIN_V1_CHG_SRC_WIRELESS = 3u,
};

/* Linux / ADSP POWER_SUPPLY_STATUS & POWER_SUPPLY_HEALTH values. */
enum {
    LIUQIN_PSY_STATUS_UNKNOWN      = 0u,
    LIUQIN_PSY_STATUS_CHARGING     = 1u,
    LIUQIN_PSY_STATUS_DISCHARGING  = 2u,
    LIUQIN_PSY_STATUS_NOT_CHARGING = 3u,
    LIUQIN_PSY_STATUS_FULL         = 4u,

    LIUQIN_PSY_HEALTH_UNKNOWN        = 0u,
    LIUQIN_PSY_HEALTH_GOOD           = 1u,
    LIUQIN_PSY_HEALTH_OVERHEAT       = 2u,
    LIUQIN_PSY_HEALTH_DEAD           = 3u,
    LIUQIN_PSY_HEALTH_OVERVOLTAGE    = 4u,
    LIUQIN_PSY_HEALTH_UNSPEC_FAILURE = 5u,
    LIUQIN_PSY_HEALTH_COLD           = 6u,
    LIUQIN_PSY_HEALTH_WARM           = 11u,
    LIUQIN_PSY_HEALTH_COOL           = 12u,
};

/* XNU IOPM.h kIOPSFamilyCode* constants (unsigned macros for strict ISO C11). */
#define LIUQIN_IOPS_FAMILY_DISCONNECTED 0u
#define LIUQIN_IOPS_FAMILY_USB_HOST     0xE0004000u
#define LIUQIN_IOPS_FAMILY_USB_DCP      0xE0004004u
#define LIUQIN_IOPS_FAMILY_USB_CDP      0xE0004005u
#define LIUQIN_IOPS_FAMILY_USB_UNKNOWN  0xE0004007u
#define LIUQIN_IOPS_FAMILY_USBC_BRICK   0xE0004008u
#define LIUQIN_IOPS_FAMILY_USBC_TYPEC   0xE0004009u
#define LIUQIN_IOPS_FAMILY_USBC_PD      0xE000400Au
#define LIUQIN_IOPS_FAMILY_AC           0xE0002000u

/* Xiaomi Pad 6 Pro (liuqin) board battery / charger specifications & wire sizes. */
enum {
    LIUQIN_BATTERY_DESIGN_MAH        = 8600u,
    LIUQIN_BATTERY_DESIGN_MV         = 3890u,
    LIUQIN_CHARGER_MAX_WATTS         = 67u,
    LIUQIN_CHG_CTRL_LIM_MAX_DEFAULT  = 15u,
    LIUQIN_CHARGE_LIMIT_OFF_PCT      = 0u,
    LIUQIN_CHARGE_LIMIT_MIN_PCT      = 60u,
    LIUQIN_CHARGE_LIMIT_MAX_PCT      = 95u,
    LIUQIN_FCC_MIN_UA                = 300000u,
    LIUQIN_FCC_MAX_UA                = 12200000u,
    LIUQIN_SDP_ICL_DEFAULT_UA        = 500000u,
    LIUQIN_ICL_MAX_UA                = 6700000u,

    LIUQIN_PMIC_STRING_LEN           = 128u,
    LIUQIN_PMIC_CHEM_LEN             = 4u,

    LIUQIN_PMIC_GLINK_HDR_SIZE       = 12u,
    LIUQIN_PMIC_REQ_UPDATE_SIZE      = 16u,
    LIUQIN_PMIC_NOTIF_SIZE           = 16u,
    LIUQIN_PMIC_TIME_RESP_SIZE       = 16u,
    LIUQIN_PMIC_PROP_MSG_SIZE        = 24u,
    LIUQIN_PMIC_ENABLE_NOTIFY_SIZE   = 28u,
    LIUQIN_PMIC_V1_STATUS_SIZE       = 40u,
    LIUQIN_PMIC_STR_RESP_SIZE        = 144u,
    LIUQIN_PMIC_V1_INFO_SIZE         = 736u,
    LIUQIN_PMIC_V1_INFO_SIZE_EXT     = 740u,
};

/* Return codes for all LiuqinPmicGlink encode/decode routines. */
typedef enum {
    LIUQIN_PMIC_OK                = 0,
    LIUQIN_PMIC_ERR_NULL          = -1,
    LIUQIN_PMIC_ERR_BUF_TOO_SMALL = -2,
    LIUQIN_PMIC_ERR_TRUNCATED     = -3,
    LIUQIN_PMIC_ERR_BAD_OWNER     = -4,
    LIUQIN_PMIC_ERR_BAD_TYPE      = -5,
    LIUQIN_PMIC_ERR_BAD_OPCODE    = -6,
    LIUQIN_PMIC_ERR_BAD_LENGTH    = -7,
    LIUQIN_PMIC_ERR_FW_RESULT     = -8,
    LIUQIN_PMIC_ERR_OUT_OF_RANGE  = -9,
    LIUQIN_PMIC_ERR_UNKNOWN_NOTIF = -10,
    LIUQIN_PMIC_ERR_MALFORMED     = -11,
} LiuqinPmicStatus;

/* Event kind produced by liuqin_pmic_parse_message(). */
typedef enum {
    LIUQIN_PMIC_EVT_NONE = 0,
    LIUQIN_PMIC_EVT_NOTIFY_ACK,
    LIUQIN_PMIC_EVT_NOTIFICATION,
    LIUQIN_PMIC_EVT_V1_INFO,
    LIUQIN_PMIC_EVT_V1_STATUS,
    LIUQIN_PMIC_EVT_V1_DISCHARGE_TIME,
    LIUQIN_PMIC_EVT_V1_CHARGE_TIME,
    LIUQIN_PMIC_EVT_V2_BAT_PROP,
    LIUQIN_PMIC_EVT_V2_BAT_PROP_SET_ACK,
    LIUQIN_PMIC_EVT_V2_USB_PROP,
    LIUQIN_PMIC_EVT_V2_USB_PROP_SET_ACK,
    LIUQIN_PMIC_EVT_V2_XM_PROP,
    LIUQIN_PMIC_EVT_V2_XM_PROP_SET_ACK,
} LiuqinPmicEventKind;

/* Decoded 12-byte PMIC GLINK packet header. */
typedef struct {
    uint32_t owner;
    uint32_t type;
    uint32_t opcode;
} LiuqinPmicGlinkHdr;

/* Summary of a single parsed PMIC GLINK frame. */
typedef struct {
    LiuqinPmicEventKind kind;
    LiuqinPmicGlinkHdr hdr;
    uint32_t property_or_notif;
    uint32_t raw_value;
    int32_t fw_result;
} LiuqinPmicParsedEvent;

/* Validity bitflags inside LiuqinPmicBatteryState.valid_mask. */
enum {
    LIUQIN_BAT_VALID_V1_INFO       = (1u << 0),
    LIUQIN_BAT_VALID_V1_STATUS     = (1u << 1),
    LIUQIN_BAT_VALID_STATUS        = (1u << 2),
    LIUQIN_BAT_VALID_HEALTH        = (1u << 3),
    LIUQIN_BAT_VALID_PRESENT       = (1u << 4),
    LIUQIN_BAT_VALID_CAPACITY      = (1u << 5),
    LIUQIN_BAT_VALID_SOH           = (1u << 6),
    LIUQIN_BAT_VALID_VOLTAGE       = (1u << 7),
    LIUQIN_BAT_VALID_CURRENT       = (1u << 8),
    LIUQIN_BAT_VALID_TEMP          = (1u << 9),
    LIUQIN_BAT_VALID_CHG_COUNTER   = (1u << 10),
    LIUQIN_BAT_VALID_CYCLES        = (1u << 11),
    LIUQIN_BAT_VALID_DESIGN        = (1u << 12),
    LIUQIN_BAT_VALID_FULL          = (1u << 13),
    LIUQIN_BAT_VALID_TTE           = (1u << 14),
    LIUQIN_BAT_VALID_TTF           = (1u << 15),
    LIUQIN_BAT_VALID_USB_ONLINE    = (1u << 16),
    LIUQIN_BAT_VALID_USB_VOLT      = (1u << 17),
    LIUQIN_BAT_VALID_USB_CURR      = (1u << 18),
    LIUQIN_BAT_VALID_USB_CURR_MAX  = (1u << 19),
    LIUQIN_BAT_VALID_USB_ADAP      = (1u << 20),
    LIUQIN_BAT_VALID_XM_POWER_MAX  = (1u << 21),
    LIUQIN_BAT_VALID_XM_FASTCHG    = (1u << 22),
    LIUQIN_BAT_VALID_CHG_CTRL_LIM  = (1u << 23),
    LIUQIN_BAT_VALID_POWER_NOW     = (1u << 24),
};

/* Freestanding stateful PMIC GLINK battery telemetry accumulator. */
typedef struct {
    uint32_t valid_mask;
    bool notify_enabled;

    /* v1 BATTMGR_BAT_INFO / BATTMGR_BAT_STATUS fields */
    uint32_t v1_power_unit;       /* 0 = mWh, 1 = mAh */
    uint32_t v1_design_cap;       /* mWh or mAh */
    uint32_t v1_last_full_cap;    /* mWh or mAh */
    uint32_t v1_design_voltage_mv;
    uint32_t v1_capacity;         /* mWh or mAh */
    uint32_t v1_rate;             /* mW or mA (unsigned magnitude) */
    uint32_t v1_battery_voltage_mv;
    uint32_t v1_battery_state;
    uint32_t v1_power_state;
    uint32_t v1_charging_source;
    uint32_t v1_temp_deci_k;

    /* v2 SM8475 battery properties */
    uint32_t v2_status;
    uint32_t v2_health;
    uint32_t v2_present;
    uint32_t v2_capacity_centi_pct; /* 0..10000 */
    uint32_t v2_soh_pct;
    uint32_t v2_voltage_uv;
    int32_t v2_current_ua;          /* Qualcomm convention: discharge-positive */
    int32_t v2_temp_centi_c;        /* 0.01 degC signed */
    uint32_t v2_chg_counter;        /* mAh on Xiaomi SM8475 (or uAh if >100000) */
    uint32_t v2_cycle_count;
    uint32_t v2_design_uah;
    uint32_t v2_full_uah;
    uint32_t v2_tte_sec;
    uint32_t v2_ttf_sec;
    int32_t v2_power_uw;
    uint32_t v2_chg_ctrl_lim;
    uint32_t v2_chg_ctrl_lim_max;

    /* USB & Xiaomi fast-charge properties */
    uint32_t usb_online;
    uint32_t usb_voltage_uv;
    uint32_t usb_current_ua;
    uint32_t usb_current_max_ua;
    uint32_t usb_adap_type;
    uint32_t xm_power_max_w;
    uint32_t xm_fastchg_mode;
    uint32_t xm_pd_verified;

    /* Policy cap configured by host (0 = disabled, 60..95 = active cap %). */
    uint32_t charge_limit_pct;

    /* Identity strings (always NUL-terminated). */
    char model_number[LIUQIN_PMIC_STRING_LEN];
    char serial_number[LIUQIN_PMIC_STRING_LEN];
    char chemistry[LIUQIN_PMIC_CHEM_LEN + 1u];

    /* Protocol counters. */
    uint32_t rx_frames;
    uint32_t rx_errors;
    uint32_t notifications;
    uint32_t fw_errors;
    uint32_t last_notification;
} LiuqinPmicBatteryState;

/* macOS IOPMPowerSource-ready normalized battery telemetry snapshot. */
typedef struct {
    bool present;
    bool external_connected;
    bool is_charging;
    bool fully_charged;
    bool discharging;
    bool charge_inhibited;
    bool at_warn_level;
    bool at_critical_level;
    bool fast_charging;
    bool soc_known;
    bool temp_valid;
    bool health_good;

    uint32_t soc_pct;                 /* 0..100 */
    uint32_t voltage_mv;              /* mV */
    int32_t current_ma;               /* signed mA: positive=charging, negative=discharging */
    int32_t power_mw;                 /* signed mW: positive=charging, negative=discharging */
    int32_t temp_deci_c;              /* signed 0.1 degC (e.g. 325 = 32.5 C) */
    uint32_t design_capacity_mah;     /* mAh */
    uint32_t full_charge_capacity_mah;/* mAh */
    uint32_t remaining_capacity_mah;  /* mAh */
    int32_t time_to_empty_min;        /* minutes, or -1 if unknown */
    int32_t time_to_full_min;         /* minutes, or -1 if unknown */
    uint32_t cycle_count;
    uint32_t health_pct;              /* 0..100 (0 if unknown) */
    uint32_t charge_limit_pct;        /* 0 = uncapped, 60..95 = active cap */
    uint32_t chg_ctrl_level;          /* 0..15 ADSP thermal cooling level */

    uint32_t adapter_mv;
    uint32_t adapter_ma;
    uint32_t adapter_watts;
    uint32_t adapter_family_code;     /* kIOPSFamilyCode* */
} LiuqinPowerSourceSnapshot;

void liuqin_pmic_state_init(LiuqinPmicBatteryState *st);
int liuqin_pmic_set_charge_limit_cap(LiuqinPmicBatteryState *st, uint32_t limit_pct);

/* Pure unit and SM8475 property-index helpers. */
bool liuqin_pmic_deci_kelvin_to_deci_c(uint32_t deci_k, int32_t *out_deci_c);
bool liuqin_pmic_centi_c_to_deci_c(int32_t centi_c, int32_t *out_deci_c);
uint32_t liuqin_pmic_sm8475_fw_prop(uint32_t sm8350_prop);
uint32_t liuqin_pmic_sm8475_host_prop(uint32_t sm8475_fw_prop);
uint32_t liuqin_pmic_adapter_family_code(uint32_t usb_adap_type, uint32_t watts);

/* Wire header encode/decode. */
int liuqin_pmic_encode_hdr(uint8_t *buf, size_t cap, uint32_t owner, uint32_t type, uint32_t opcode);
int liuqin_pmic_decode_hdr(const uint8_t *buf, size_t len, LiuqinPmicGlinkHdr *out);

/* BATTMGR v1/v2 request builders. */
int liuqin_pmic_build_enable_notify(uint8_t *buf, size_t cap, uint32_t battery_id,
                                    uint32_t low_pct, uint32_t high_pct, size_t *out_len);
int liuqin_pmic_build_bat_info_req(uint8_t *buf, size_t cap, uint32_t battery_id, size_t *out_len);
int liuqin_pmic_build_bat_status_req(uint8_t *buf, size_t cap, uint32_t battery_id, size_t *out_len);
int liuqin_pmic_build_time_req(uint8_t *buf, size_t cap, uint32_t opcode,
                               uint32_t battery_id, uint32_t param, size_t *out_len);
int liuqin_pmic_build_prop_get(uint8_t *buf, size_t cap, uint32_t opcode,
                               uint32_t battery_id, uint32_t property, size_t *out_len);
int liuqin_pmic_build_prop_set(uint8_t *buf, size_t cap, uint32_t opcode,
                               uint32_t battery_id, uint32_t property, uint32_t value,
                               size_t *out_len);
int liuqin_pmic_build_chg_ctrl_limit_req(uint8_t *buf, size_t cap, uint32_t level,
                                         uint32_t max_level, size_t *out_len);
int liuqin_pmic_build_fcc_req(uint8_t *buf, size_t cap, uint32_t fcc_ua, size_t *out_len);
int liuqin_pmic_build_usb_icl_req(uint8_t *buf, size_t cap, uint32_t icl_ua, size_t *out_len);

/* Response & notification parser and macOS IOPMPowerSource snapshot converter. */
int liuqin_pmic_parse_message(LiuqinPmicBatteryState *st, const uint8_t *buf, size_t len,
                              LiuqinPmicParsedEvent *event_out);
int liuqin_pmic_build_snapshot(const LiuqinPmicBatteryState *st, LiuqinPowerSourceSnapshot *out);

#ifdef __cplusplus
}
#endif

#endif /* LIUQIN_PMIC_GLINK_H */
