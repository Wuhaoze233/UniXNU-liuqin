/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Xiaomi Pad 6 Pro (liuqin, Qualcomm SM8475 / Snapdragon 8+ Gen 1)
 * Phase 5 SM8475 SLPI/SSC Sensor Sample Decoder, 4-Orientation Auto-Rotation
 * Engine, and ALS Auto-Brightness Target Advisor.
 *
 * VERIFIED HARDWARE FACTS (cross-checked against yzddmr6/linux-sm8450-liuqin
 * sm8475-xiaomi-liuqin.dts + sm8450.dtsi and UniXNU-liuqin boards/liuqin/):
 *   - remoteproc_slpi: remoteproc@02400000 (size 0x4000), qcom,sm8450-slpi-pas
 *   - SLPI firmware:   qcom/sm8475/liuqin/slpi.mbn
 *   - slpi_mem:        0x88000000 + 0x01900000 (25 MiB, no-map)
 *   - IPCC doorbell:   0x0ED18000, IPCC_CLIENT_SLPI=4, GLINK_QMP=0, SMP2P=2
 *   - SMEM v12:        0x80900000 + 0x00200000, remote-pid=3 (SLPI), local=0 (APPS)
 *   - GLINK SMEM:      items 478 (desc), 479 (FIFO_0), 480 (FIFO_1), edge "slpi"
 *   - SMP2P SLPI:      items 481 (out), 430 (in); SMMU CB1 SID 0x0541
 *   - QMI SEE service: SNS_CLIENT_SVC_ID_V01 (0x0190 / 400)
 *   - Hall switches:   TLMM gpio10 (SW_LID active-low, 150 ms debounce),
 *                      TLMM gpio23 (SW_TABLET_MODE active-high, magnet=docked)
 *   - Panel geometry:  1800x2880 physical portrait -> 2880x1800 default landscape 0 deg
 *                      (DPU panel_rotation = (logical_orient + 90) % 360)
 *   - Backlight IC:    Kinetic KTZ8866 (i2c1@0x984000 addr 0x11), fed via macOS
 *                      normalized brightness 0..65535 -> LiuqinDisplayPipeline CIE-1931
 *
 * Pure ISO C11, zero dynamic allocation, zero floating point (fixed-point Q16 /
 * milli-g / milli-dps / milli-lux arithmetic).
 * Compatible with Linux host tests and arm64e-apple-ios27.0 (-mkernel -Werror).
 */

#ifndef LIUQIN_SLPI_SENSORS_H
#define LIUQIN_SLPI_SENSORS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------
 * SM8475 SLPI / SSC & liuqin Hardware Constants
 * ------------------------------------------------------------------------- */

#define LIUQIN_SLPI_RPROC_BASE             0x02400000ULL
#define LIUQIN_SLPI_RPROC_SIZE             0x00004000u
#define LIUQIN_SLPI_MEM_BASE               0x88000000ULL
#define LIUQIN_SLPI_MEM_SIZE               0x01900000u   /* 25 MiB */
#define LIUQIN_SLPI_FIRMWARE_NAME          "qcom/sm8475/liuqin/slpi.mbn"

#define LIUQIN_SLPI_IPCC_BASE              0x0ED18000ULL
#define LIUQIN_SLPI_IPCC_CLIENT_ID         4u            /* IPCC_CLIENT_SLPI */
#define LIUQIN_SLPI_IPCC_SIGNAL_GLINK      0u            /* IPCC_MPROC_SIGNAL_GLINK_QMP */
#define LIUQIN_SLPI_IPCC_SIGNAL_SMP2P      2u            /* IPCC_MPROC_SIGNAL_SMP2P */

#define LIUQIN_SLPI_SMEM_BASE              0x80900000ULL
#define LIUQIN_SLPI_SMEM_SIZE              0x00200000u   /* 2 MiB */
#define LIUQIN_SLPI_SMEM_HOST_APPS         0u
#define LIUQIN_SLPI_SMEM_HOST_SLPI         3u
#define LIUQIN_SLPI_SMEM_DESC_ITEM         478u
#define LIUQIN_SLPI_SMEM_FIFO0_ITEM        479u
#define LIUQIN_SLPI_SMEM_FIFO1_ITEM        480u
#define LIUQIN_SLPI_SMP2P_OUT_ITEM         481u
#define LIUQIN_SLPI_SMP2P_IN_ITEM          430u
#define LIUQIN_SLPI_SMMU_CB1_SID           0x0541u

#define LIUQIN_SLPI_GLINK_EDGE_LABEL       "slpi"
#define LIUQIN_SLPI_GLINK_CHAN_FASTRPC     "fastrpcglink-apps-dsp"
#define LIUQIN_SLPI_QMI_SVC_SNS_CLIENT     0x0190u       /* SNS_CLIENT_SVC_ID_V01 (400) */

#define LIUQIN_HALL_LID_GPIO               10u           /* TLMM gpio10, SW_LID active-low */
#define LIUQIN_HALL_TABLET_MODE_GPIO       23u           /* TLMM gpio23, SW_TABLET_MODE active-high */

/* Display dimensions aligned with boards/liuqin/board.toml & LiuqinDisplayPipeline.h */
#define LIUQIN_SENSORS_PANEL_PORTRAIT_W    1800u
#define LIUQIN_SENSORS_PANEL_PORTRAIT_H    2880u
#define LIUQIN_SENSORS_LANDSCAPE_W         2880u
#define LIUQIN_SENSORS_LANDSCAPE_H         1800u

/* -------------------------------------------------------------------------
 * QMI / SSC Wire Protocol Framing Constants
 * ------------------------------------------------------------------------- */

#define LIUQIN_QMI_HDR_BYTES               7u
#define LIUQIN_QMI_TLV_HDR_BYTES           3u
#define LIUQIN_QMI_MAX_PACKET_BYTES        256u

#define LIUQIN_QMI_CNTL_REQ                0x00u
#define LIUQIN_QMI_CNTL_RESP               0x02u
#define LIUQIN_QMI_CNTL_IND                0x04u

#define LIUQIN_QMI_MSG_SNS_CLIENT_REQ      0x0020u
#define LIUQIN_QMI_MSG_SNS_CLIENT_RESP     0x0020u
#define LIUQIN_QMI_MSG_SNS_CLIENT_IND      0x0022u

/* SSC sensor sample TLV tags inside SNS_CLIENT_IND */
#define LIUQIN_SSC_TLV_CLIENT_ID           0x01u  /* u32 LE (4 B) */
#define LIUQIN_SSC_TLV_SENSOR_TYPE         0x02u  /* u8 (1 B): LiuqinSlpiSensorType */
#define LIUQIN_SSC_TLV_TIMESTAMP_NS        0x03u  /* u64 LE (8 B): monotonic ns */
#define LIUQIN_SSC_TLV_ACCEL_MG            0x10u  /* 3x i32 LE (12 B): ax, ay, az in milli-g */
#define LIUQIN_SSC_TLV_GYRO_MDPS           0x11u  /* 3x i32 LE (12 B): gx, gy, gz in milli-dps */
#define LIUQIN_SSC_TLV_ALS_MLUX            0x12u  /* u32 LE (4 B): ambient lux in milli-lux */
#define LIUQIN_SSC_TLV_ACCURACY            0x13u  /* u8 (1 B): 0..3 */
#define LIUQIN_SSC_TLV_SAMPLE_STATUS       0x14u  /* i32 LE (4 B) */
#define LIUQIN_SSC_TLV_BATCH_SEQ           0x15u  /* u32 LE (4 B) */

/* Physical sanity limits for QMI sensor sample validation */
#define LIUQIN_SLPI_ACCEL_MAX_ABS_MG       32000   /* +/- 32 g */
#define LIUQIN_SLPI_GYRO_MAX_ABS_MDPS      4000000 /* +/- 4000 dps */
#define LIUQIN_SLPI_ALS_MAX_MLUX           100000000u /* 100,000 lux */
#define LIUQIN_SLPI_ALS_WIRE_MAX_MLUX      200000000u /* 200,000 lux hard wire reject ceiling */

/* -------------------------------------------------------------------------
 * Fixed-Point & Engine Default Constants
 * ------------------------------------------------------------------------- */

#define LIUQIN_Q16_ONE                     65536
#define LIUQIN_Q16_SHIFT                   16u

#define LIUQIN_ORIENT_DEFAULT_ALPHA_Q16    16384u  /* 0.25 EMA smoothing */
#define LIUQIN_ORIENT_DEFAULT_FLAT_Z_MG    820     /* |az| > 820 mg holds previous orientation */
#define LIUQIN_ORIENT_DEFAULT_HYST_DEG     12u     /* +/- 12 deg hysteresis around 45 deg */
#define LIUQIN_ORIENT_DEFAULT_DWELL_MS     400u    /* 400 ms dwell debounce */
#define LIUQIN_ORIENT_DEFAULT_MIN_MAG_MG   400     /* 0.4 g free-fall reject */
#define LIUQIN_ORIENT_DEFAULT_MAX_MAG_MG   2200    /* 2.2 g shock/shake reject */

#define LIUQIN_ALS_BRIGHTNESS_MIN_U16      4096u   /* ~6.25% comfortable dark-room floor */
#define LIUQIN_ALS_BRIGHTNESS_MAX_U16      65535u  /* 100% normalized macOS brightness */
#define LIUQIN_ALS_DEFAULT_RISE_ALPHA_Q16  24576u  /* 0.375 responsive brightening */
#define LIUQIN_ALS_DEFAULT_FALL_ALPHA_Q16  12288u  /* 0.1875 damped shadow rejection */
#define LIUQIN_ALS_DEFAULT_RISE_HYST_PCT   15u     /* +15% lux increase to brighten */
#define LIUQIN_ALS_DEFAULT_FALL_HYST_PCT   20u     /* -20% lux decrease to dim */
#define LIUQIN_ALS_DEFAULT_MIN_LUX_MLUX    2000u   /* 2.0 lux minimum absolute delta */
#define LIUQIN_ALS_DEFAULT_DEADBAND_U16    640u    /* ~1% brightness change deadband */
#define LIUQIN_ALS_DEFAULT_RISE_DWELL_MS   600u    /* 600 ms dwell to brighten */
#define LIUQIN_ALS_DEFAULT_FALL_DWELL_MS   1500u   /* 1500 ms dwell to dim */

/* -------------------------------------------------------------------------
 * Status Codes & Enumerations
 * ------------------------------------------------------------------------- */

typedef enum LiuqinSlpiStatus {
    LIUQIN_SLPI_OK                =  0,
    LIUQIN_SLPI_ERR_NULL          = -1,
    LIUQIN_SLPI_ERR_INVALID_ARG   = -2,
    LIUQIN_SLPI_ERR_TOO_SMALL     = -3,
    LIUQIN_SLPI_ERR_TRUNCATED     = -4,
    LIUQIN_SLPI_ERR_BAD_HEADER    = -5,
    LIUQIN_SLPI_ERR_BAD_TLV       = -6,
    LIUQIN_SLPI_ERR_RANGE         = -7,
    LIUQIN_SLPI_ERR_MISSING_FIELD = -8,
    LIUQIN_SLPI_ERR_DUPLICATE     = -9,
    LIUQIN_SLPI_ERR_STATE         = -10
} LiuqinSlpiStatus;

typedef enum LiuqinSlpiSensorType {
    LIUQIN_SLPI_SENSOR_NONE  = 0u,
    LIUQIN_SLPI_SENSOR_ACCEL = 1u,
    LIUQIN_SLPI_SENSOR_GYRO  = 2u,
    LIUQIN_SLPI_SENSOR_ALS   = 3u
} LiuqinSlpiSensorType;

/* Logical macOS desktop orientation relative to default Xiaomi Pad 6 Pro landscape (0 deg = 2880x1800) */
typedef enum LiuqinOrientation {
    LIUQIN_ORIENT_LANDSCAPE_0   = 0u,   /* Default landscape 2880x1800, DPU panel_rotation = 90 deg */
    LIUQIN_ORIENT_PORTRAIT_90   = 90u,  /* Portrait 1800x2880 (90 deg CW), DPU panel_rotation = 180 deg */
    LIUQIN_ORIENT_LANDSCAPE_180 = 180u, /* Inverted landscape 2880x1800, DPU panel_rotation = 270 deg */
    LIUQIN_ORIENT_PORTRAIT_270  = 270u  /* Native portrait 1800x2880, DPU panel_rotation = 0 deg */
} LiuqinOrientation;

typedef enum LiuqinSlpiMountPreset {
    LIUQIN_SLPI_MOUNT_LIUQIN_PORTRAIT = 0u, /* Raw 1800x2880 portrait sensor -> 2880x1800 landscape 0 deg */
    LIUQIN_SLPI_MOUNT_IDENTITY        = 1u  /* Pre-aligned canonical landscape axes (+Y up, +X right, +Z out) */
} LiuqinSlpiMountPreset;

/* -------------------------------------------------------------------------
 * Decoded QMI / SSC Sensor Sample
 * ------------------------------------------------------------------------- */

typedef struct LiuqinSlpiAccelData {
    int32_t ax_mg;
    int32_t ay_mg;
    int32_t az_mg;
} LiuqinSlpiAccelData;

typedef struct LiuqinSlpiGyroData {
    int32_t gx_mdps;
    int32_t gy_mdps;
    int32_t gz_mdps;
} LiuqinSlpiGyroData;

typedef struct LiuqinSlpiAlsData {
    uint32_t mlux; /* Ambient illuminance in milli-lux (0 .. 100,000,000) */
} LiuqinSlpiAlsData;

typedef struct LiuqinSlpiSample {
    uint16_t             txn_id;
    uint16_t             msg_id;
    uint32_t             client_id;
    uint32_t             batch_seq;
    int32_t              sample_status;
    uint64_t             timestamp_ns;
    LiuqinSlpiSensorType sensor_type;
    uint8_t              accuracy;
    bool                 has_timestamp;
    union {
        LiuqinSlpiAccelData accel;
        LiuqinSlpiGyroData  gyro;
        LiuqinSlpiAlsData   als;
    } data;
} LiuqinSlpiSample;

/* Decode a QMI SNS_CLIENT_IND wire frame into a validated LiuqinSlpiSample. */
LiuqinSlpiStatus liuqin_slpi_decode_qmi_sample(const uint8_t *buf,
                                               size_t len,
                                               LiuqinSlpiSample *out_sample);

/* Encode a LiuqinSlpiSample into a QMI SNS_CLIENT_IND wire frame. */
LiuqinSlpiStatus liuqin_slpi_encode_qmi_sample(const LiuqinSlpiSample *sample,
                                               uint8_t *out_buf,
                                               size_t out_cap,
                                               size_t *out_len);

/* -------------------------------------------------------------------------
 * Fixed-Point 4-Orientation Auto-Rotation Engine (Zero Float)
 * ------------------------------------------------------------------------- */

typedef struct LiuqinOrientationConfig {
    int8_t   mount_matrix[9];     /* Row-major 3x3 signed permutation matrix (det = +/-1) */
    uint32_t ema_alpha_q16;       /* [1..65536], default 16384 (0.25) */
    int32_t  flat_z_threshold_mg; /* Default 820 mg (|az| > 820 holds previous orientation) */
    uint32_t hysteresis_deg;      /* [0..35], default 12 deg around 45 deg boundaries */
    uint32_t dwell_ms;            /* Default 400 ms dwell debounce */
    int32_t  min_gravity_mg;      /* Default 400 mg free-fall reject */
    int32_t  max_gravity_mg;      /* Default 2200 mg shock reject */
} LiuqinOrientationConfig;

typedef struct LiuqinOrientationEngine {
    LiuqinOrientationConfig cfg;
    bool                    initialized;
    bool                    filter_seeded;

    /* Filtered canonical-landscape gravity vector in Q16 milli-g */
    int64_t                 filt_x_q16;
    int64_t                 filt_y_q16;
    int64_t                 filt_z_q16;
    int32_t                 filt_x_mg;
    int32_t                 filt_y_mg;
    int32_t                 filt_z_mg;
    uint32_t                last_angle_cdeg; /* [0..35999], 0.01 deg precision */
    uint64_t                last_sample_ns;

    /* Orientation & debounce state */
    LiuqinOrientation       sensor_orientation;
    LiuqinOrientation       locked_orientation;
    LiuqinOrientation       effective_orientation;
    bool                    is_flat;
    bool                    pending_valid;
    LiuqinOrientation       pending_orientation;
    uint64_t                pending_since_ns;

    /* Hardware policy override flags */
    bool                    rotation_lock;
    bool                    keyboard_docked;
    bool                    lid_closed;

    /* Telemetry counters */
    uint64_t                samples_accepted;
    uint64_t                samples_rejected_mag;
    uint64_t                samples_dropped_lid;
    uint64_t                rotation_commits;
} LiuqinOrientationEngine;

typedef struct LiuqinOrientationStepResult {
    LiuqinOrientation effective_orientation;
    LiuqinOrientation sensor_orientation;
    uint32_t          panel_rotation_deg; /* 0/90/180/270 for LiuqinDisplayPipeline */
    uint32_t          logical_width;
    uint32_t          logical_height;
    uint32_t          angle_cdeg;
    bool              orientation_changed;
    bool              is_flat;
    bool              pending_active;
    bool              suspended;
    bool              sample_ignored;
} LiuqinOrientationStepResult;

void liuqin_orient_default_config(LiuqinOrientationConfig *out_cfg,
                                  LiuqinSlpiMountPreset preset);
bool liuqin_orient_mount_matrix_valid(const int8_t matrix[9]);
void liuqin_orient_apply_mount_matrix(const int8_t matrix[9],
                                      int32_t raw_x,
                                      int32_t raw_y,
                                      int32_t raw_z,
                                      int32_t *out_x,
                                      int32_t *out_y,
                                      int32_t *out_z);

/* Fixed-point integer atan2 returning [0..35999] centidegrees where
 * (0, +1000)=0, (+1000, 0)=9000, (0, -1000)=18000, (-1000, 0)=27000. */
uint32_t liuqin_orient_atan2_cdeg(int32_t x, int32_t y);

uint32_t liuqin_orient_to_panel_rotation(LiuqinOrientation orient);
void liuqin_orient_dimensions(LiuqinOrientation orient,
                              uint32_t *out_width,
                              uint32_t *out_height);

LiuqinSlpiStatus liuqin_orient_init(LiuqinOrientationEngine *eng,
                                    const LiuqinOrientationConfig *cfg);
LiuqinSlpiStatus liuqin_orient_set_mount_matrix(LiuqinOrientationEngine *eng,
                                                const int8_t matrix[9]);
LiuqinSlpiStatus liuqin_orient_update(LiuqinOrientationEngine *eng,
                                      int32_t raw_ax_mg,
                                      int32_t raw_ay_mg,
                                      int32_t raw_az_mg,
                                      uint64_t timestamp_ns,
                                      LiuqinOrientationStepResult *out_res);

/* Hardware policy controls (returns true if effective_orientation changed). */
bool liuqin_orient_set_rotation_lock(LiuqinOrientationEngine *eng, bool locked);
bool liuqin_orient_set_locked_orientation(LiuqinOrientationEngine *eng,
                                          LiuqinOrientation orient);
bool liuqin_orient_set_keyboard_docked(LiuqinOrientationEngine *eng, bool docked);
void liuqin_orient_set_lid_closed(LiuqinOrientationEngine *eng, bool closed);
bool liuqin_orient_is_polling_suspended(const LiuqinOrientationEngine *eng);

/* -------------------------------------------------------------------------
 * Fixed-Point ALS Auto-Brightness Target Advisor (0..65535 for KTZ8866)
 * ------------------------------------------------------------------------- */

typedef struct LiuqinAlsConfig {
    uint32_t rise_alpha_q16;    /* EMA smoothing when ambient light rises */
    uint32_t fall_alpha_q16;    /* EMA smoothing when ambient light falls */
    uint32_t rise_hyst_pct;     /* Relative % lux increase required to brighten */
    uint32_t fall_hyst_pct;     /* Relative % lux decrease required to dim */
    uint32_t min_lux_delta_mlux;/* Minimum absolute lux change (milli-lux) */
    uint16_t deadband_u16;      /* Minimum brightness target change (0..65535) */
    uint16_t min_brightness_u16;/* Minimum auto-brightness floor (never 0) */
    uint16_t max_brightness_u16;/* Maximum auto-brightness ceiling (<= 65535) */
    uint32_t rise_dwell_ms;     /* Dwell time before committing brighter target */
    uint32_t fall_dwell_ms;     /* Dwell time before committing dimmer target */
} LiuqinAlsConfig;

typedef struct LiuqinAlsAdvisor {
    LiuqinAlsConfig cfg;
    bool            initialized;
    bool            seeded;
    bool            enabled;
    bool            lid_closed;

    uint64_t        filt_mlux_q16;
    uint32_t        filt_mlux;
    uint32_t        committed_mlux;
    uint16_t        target_u16;
    int32_t         user_bias_u16;

    bool            pending_valid;
    bool            pending_rising;
    uint16_t        pending_target_u16;
    uint64_t        pending_since_ns;
    uint64_t        last_sample_ns;

    uint64_t        samples_accepted;
    uint64_t        samples_dropped_lid;
    uint64_t        target_updates;
} LiuqinAlsAdvisor;

typedef struct LiuqinAlsStepResult {
    uint32_t filtered_mlux;
    uint32_t filtered_lux;
    uint16_t target_u16;
    bool     target_changed;
    bool     suspended;
} LiuqinAlsStepResult;

/* Stateless smooth log-like piecewise fixed-point curve: mlux (0..100,000,000) -> 0..65535. */
uint16_t liuqin_als_lux_to_brightness_u16(uint32_t mlux);

void liuqin_als_default_config(LiuqinAlsConfig *out_cfg);
LiuqinSlpiStatus liuqin_als_init(LiuqinAlsAdvisor *adv, const LiuqinAlsConfig *cfg);
LiuqinSlpiStatus liuqin_als_update(LiuqinAlsAdvisor *adv,
                                   uint32_t mlux,
                                   uint64_t timestamp_ns,
                                   LiuqinAlsStepResult *out_res);
void liuqin_als_set_enabled(LiuqinAlsAdvisor *adv, bool enabled);
void liuqin_als_set_lid_closed(LiuqinAlsAdvisor *adv, bool closed);
bool liuqin_als_set_user_bias(LiuqinAlsAdvisor *adv, int32_t bias_u16, uint16_t *out_target_u16);

/* -------------------------------------------------------------------------
 * IOKit / Host Sensors Bridge C ABI (LiuqinSensorsAuthDriver.cpp)
 * ------------------------------------------------------------------------- */

typedef void (*LiuqinOrientationChangeFn)(LiuqinOrientation new_orient,
                                          uint32_t panel_rotation_deg,
                                          uint32_t logical_w,
                                          uint32_t logical_h,
                                          void *ctx);

typedef void (*LiuqinAutoBrightnessFn)(uint16_t target_u16,
                                       uint32_t filtered_mlux,
                                       void *ctx);

typedef struct LiuqinSensorsBridgeStatus {
    bool              initialized;
    LiuqinOrientation effective_orientation;
    LiuqinOrientation sensor_orientation;
    uint32_t          panel_rotation_deg;
    uint32_t          logical_width;
    uint32_t          logical_height;
    int32_t           gravity_x_mg;
    int32_t           gravity_y_mg;
    int32_t           gravity_z_mg;
    int32_t           gyro_x_mdps;
    int32_t           gyro_y_mdps;
    int32_t           gyro_z_mdps;
    uint32_t          angle_cdeg;
    bool              is_flat;
    bool              rotation_lock;
    bool              keyboard_docked;
    bool              lid_closed;
    bool              polling_suspended;
    bool              auto_brightness_enabled;
    uint32_t          ambient_mlux;
    uint32_t          ambient_lux;
    uint16_t          auto_brightness_u16;
    uint64_t          qmi_frames_decoded;
    uint64_t          qmi_frames_rejected;
    uint64_t          orientation_events;
    uint64_t          brightness_events;
} LiuqinSensorsBridgeStatus;

LiuqinSlpiStatus liuqin_sensors_bridge_init(const LiuqinOrientationConfig *orient_cfg,
                                            const LiuqinAlsConfig *als_cfg);
void liuqin_sensors_bridge_shutdown(void);
void liuqin_sensors_bridge_set_callbacks(LiuqinOrientationChangeFn orient_cb,
                                         LiuqinAutoBrightnessFn brt_cb,
                                         void *ctx);
LiuqinSlpiStatus liuqin_sensors_bridge_ingest_qmi(const uint8_t *buf, size_t len);
LiuqinSlpiStatus liuqin_sensors_bridge_ingest_accel(int32_t ax_mg,
                                                    int32_t ay_mg,
                                                    int32_t az_mg,
                                                    uint64_t timestamp_ns);
LiuqinSlpiStatus liuqin_sensors_bridge_ingest_als(uint32_t mlux, uint64_t timestamp_ns);
LiuqinSlpiStatus liuqin_sensors_bridge_set_rotation_lock(bool locked);
LiuqinSlpiStatus liuqin_sensors_bridge_set_keyboard_docked(bool docked);
LiuqinSlpiStatus liuqin_sensors_bridge_set_lid_closed(bool closed);
LiuqinSlpiStatus liuqin_sensors_bridge_set_auto_brightness(bool enabled);
LiuqinSlpiStatus liuqin_sensors_bridge_set_brightness_bias(int32_t bias_u16);
LiuqinSlpiStatus liuqin_sensors_bridge_get_status(LiuqinSensorsBridgeStatus *out_status);

#ifdef __cplusplus
}
#endif

#endif /* LIUQIN_SLPI_SENSORS_H */
