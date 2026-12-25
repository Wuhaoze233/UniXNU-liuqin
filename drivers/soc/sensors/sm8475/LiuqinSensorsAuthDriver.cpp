// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi Pad 6 Pro (liuqin, SM8475) Phase 5 SLPI Sensors & AppleAuthStore Bridge.
//
// Publishes two IOKit IOService nodes under #ifdef KERNEL (using ONLY standard XNU
// Kernel.framework headers so it compiles cleanly under arm64e-apple-ios27.0
// -mkernel -Werror as well as Linux C++17 host tests):
//   1. "liuqin-sensors"    — 4-orientation auto-rotation (0/90/180/270 deg),
//                            filtered ambient lux, auto-brightness target advisor
//                            (0..65535 feeding LiuqinDisplayPipeline / KTZ8866),
//                            and Hall Lid / Magnetic Keyboard Cover / Rotation Lock policy.
//   2. "liuqin-auth-store" — deterministic Mac17,11 platform identity
//                            (IOPlatformSerialNumber, IOPlatformUUID, MLB, ROM) derived
//                            strictly from non-volatile /chosen/unique-chip-id +
//                            persistent wlan_mac.bin, plus 512-byte 'LQAS' dual-copy A/B
//                            AppleAuthStore NVRAM slot API.
//
// Keeps static __DATA minimal (zero-initialized BSS state only, zero static ctors).

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "LiuqinSlpiSensors.h"
#include "LiuqinAuthIdentity.h"

#ifdef KERNEL
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#endif

#if defined(__APPLE__)
#define LIUQIN_SA_WEAK_IMPORT __attribute__((weak_import))
#else
#define LIUQIN_SA_WEAK_IMPORT __attribute__((weak))
#endif

extern "C" {
/* Optional weak link into Phase 3 LiuqinDisplayBacklightBridge (libLiuqinDisplayBridge.a). */
int liuqin_display_bridge_set_brightness_u16(uint16_t value_u16,
                                             uint16_t ramp_frames) LIUQIN_SA_WEAK_IMPORT;
}

namespace {

constexpr uint16_t kDefaultAlsRampFrames = 12u; /* ~100 ms smooth ramp at 120 Hz */

struct SensorsBridgeState {
    bool                      initialized;
    LiuqinOrientationEngine   orient;
    LiuqinAlsAdvisor          als;
    int32_t                   lastGyroX;
    int32_t                   lastGyroY;
    int32_t                   lastGyroZ;
    uint64_t                  qmiDecoded;
    uint64_t                  qmiRejected;
    uint64_t                  orientEvents;
    uint64_t                  brightnessEvents;
    LiuqinOrientationChangeFn orientCb;
    LiuqinAutoBrightnessFn    brtCb;
    void                     *cbCtx;
};

struct AuthBridgeState {
    bool                  initialized;
    bool                  nvramLoaded;
    bool                  nvramDirty;
    bool                  recoveryTriggered;
    uint8_t               activeBank;
    uint8_t               nextWriteBank;
    LiuqinAuthIdentity    identity;
    LiuqinAuthStoreRecord store;
};

/* Zero-initialized BSS storage: minimal __DATA footprint, zero static constructors. */
SensorsBridgeState gSensors;
AuthBridgeState    gAuth;

#ifdef KERNEL

IOLock *gSensorsAuthLock = nullptr;

IOLock *driverLock()
{
    IOLock *l = __atomic_load_n(&gSensorsAuthLock, __ATOMIC_ACQUIRE);
    if (l) {
        return l;
    }
    IOLock *cand = IOLockAlloc();
    if (!cand) {
        return nullptr;
    }
    if (!__atomic_compare_exchange_n(&gSensorsAuthLock, &l, cand, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        IOLockFree(cand);
        return l;
    }
    return cand;
}

class ScopedDriverLock {
    IOLock *lock_;
public:
    explicit ScopedDriverLock(IOLock *l) : lock_(l) {
        if (lock_) {
            IOLockLock(lock_);
        }
    }
    ~ScopedDriverLock() {
        if (lock_) {
            IOLockUnlock(lock_);
        }
    }
};

#endif // KERNEL

struct PendingSensorNotify {
    bool                      hasOrient;
    LiuqinOrientation         orient;
    uint32_t                  panelRot;
    uint32_t                  logicalW;
    uint32_t                  logicalH;
    LiuqinOrientationChangeFn orientCb;

    bool                      hasBrightness;
    uint16_t                  targetU16;
    uint32_t                  filteredMlux;
    LiuqinAutoBrightnessFn    brtCb;

    void                     *cbCtx;
};

void dispatchSensorNotify(const PendingSensorNotify &n)
{
    if (n.hasOrient && n.orientCb != nullptr) {
        n.orientCb(n.orient, n.panelRot, n.logicalW, n.logicalH, n.cbCtx);
    }
    if (n.hasBrightness) {
        if (n.brtCb != nullptr) {
            n.brtCb(n.targetU16, n.filteredMlux, n.cbCtx);
        } else if (liuqin_display_bridge_set_brightness_u16 != nullptr) {
            (void)liuqin_display_bridge_set_brightness_u16(n.targetU16, kDefaultAlsRampFrames);
        }
    }
}

void secureZeroLocal(void *ptr, size_t len)
{
    volatile uint8_t *p = static_cast<volatile uint8_t *>(ptr);
    for (size_t i = 0u; i < len; ++i) {
        p[i] = 0u;
    }
}

void fillSensorsStatusLocked(const SensorsBridgeState *st, LiuqinSensorsBridgeStatus *out)
{
    memset(out, 0, sizeof(*out));
    if (!st || !st->initialized) {
        return;
    }
    out->initialized             = true;
    out->effective_orientation   = st->orient.effective_orientation;
    out->sensor_orientation      = st->orient.sensor_orientation;
    out->panel_rotation_deg      = liuqin_orient_to_panel_rotation(st->orient.effective_orientation);
    liuqin_orient_dimensions(st->orient.effective_orientation,
                             &out->logical_width,
                             &out->logical_height);
    out->gravity_x_mg            = st->orient.filt_x_mg;
    out->gravity_y_mg            = st->orient.filt_y_mg;
    out->gravity_z_mg            = st->orient.filt_z_mg;
    out->gyro_x_mdps             = st->lastGyroX;
    out->gyro_y_mdps             = st->lastGyroY;
    out->gyro_z_mdps             = st->lastGyroZ;
    out->angle_cdeg              = st->orient.last_angle_cdeg;
    out->is_flat                 = st->orient.is_flat;
    out->rotation_lock           = st->orient.rotation_lock;
    out->keyboard_docked         = st->orient.keyboard_docked;
    out->lid_closed              = st->orient.lid_closed;
    out->polling_suspended       = liuqin_orient_is_polling_suspended(&st->orient);
    out->auto_brightness_enabled = st->als.enabled;
    out->ambient_mlux            = st->als.filt_mlux;
    out->ambient_lux             = st->als.filt_mlux / 1000u;
    out->auto_brightness_u16     = st->als.target_u16;
    out->qmi_frames_decoded      = st->qmiDecoded;
    out->qmi_frames_rejected     = st->qmiRejected;
    out->orientation_events      = st->orientEvents;
    out->brightness_events       = st->brightnessEvents;
}

void fillAuthStatusLocked(const AuthBridgeState *st, LiuqinAuthBridgeStatus *out)
{
    memset(out, 0, sizeof(*out));
    if (!st || !st->initialized) {
        return;
    }
    out->initialized        = true;
    out->identity_valid     = st->identity.valid;
    out->rom_from_wlan_mac  = st->identity.rom_from_wlan_mac;
    out->nvram_loaded       = st->nvramLoaded;
    out->nvram_dirty        = st->nvramDirty;
    out->recovery_triggered = st->recoveryTriggered;
    out->active_bank        = st->activeBank;
    out->next_write_bank    = st->nextWriteBank;
    out->slot_bitmap        = st->store.slot_bitmap;
    out->sequence           = st->store.sequence;
    memcpy(out->mac_model, st->identity.mac_model, sizeof(out->mac_model));
    memcpy(out->serial, st->identity.serial, sizeof(out->serial));
    memcpy(out->mlb, st->identity.mlb, sizeof(out->mlb));
    memcpy(out->rom, st->identity.rom, sizeof(out->rom));
    memcpy(out->uuid_str, st->identity.uuid_str, sizeof(out->uuid_str));
}

} // namespace

#ifdef KERNEL

class LiuqinSlpiSensorsService : public IOService {
    OSDeclareDefaultStructors(LiuqinSlpiSensorsService)

    static bool extractBool(OSObject *obj, bool *outVal) {
        if (!obj || !outVal) {
            return false;
        }
        if (OSBoolean *b = OSDynamicCast(OSBoolean, obj)) {
            *outVal = b->getValue();
            return true;
        }
        if (OSNumber *n = OSDynamicCast(OSNumber, obj)) {
            *outVal = (n->unsigned32BitValue() != 0u);
            return true;
        }
        return false;
    }

    static bool extractI32(OSObject *obj, int32_t *outVal) {
        if (!obj || !outVal) {
            return false;
        }
        if (OSNumber *n = OSDynamicCast(OSNumber, obj)) {
            *outVal = static_cast<int32_t>(n->unsigned32BitValue());
            return true;
        }
        return false;
    }

public:
    void configureService() {
        setName("liuqin-sensors");
        setProperty("model", "Xiaomi Pad 6 Pro");
        setProperty("compatible", "xiaomi,liuqin-slpi-sensors");
        setProperty("slpi-firmware", LIUQIN_SLPI_FIRMWARE_NAME);
        setProperty("slpi-rproc-base", static_cast<unsigned long long>(LIUQIN_SLPI_RPROC_BASE), 64);
        setProperty("slpi-mem-base", static_cast<unsigned long long>(LIUQIN_SLPI_MEM_BASE), 64);
        setProperty("slpi-mem-size", static_cast<unsigned long long>(LIUQIN_SLPI_MEM_SIZE), 32);
        setProperty("slpi-ipcc-base", static_cast<unsigned long long>(LIUQIN_SLPI_IPCC_BASE), 64);
        setProperty("slpi-ipcc-client", static_cast<unsigned long long>(LIUQIN_SLPI_IPCC_CLIENT_ID), 32);
        setProperty("slpi-smem-host", static_cast<unsigned long long>(LIUQIN_SLPI_SMEM_HOST_SLPI), 32);
        setProperty("slpi-glink-edge", LIUQIN_SLPI_GLINK_EDGE_LABEL);
        setProperty("qmi-service-id", static_cast<unsigned long long>(LIUQIN_SLPI_QMI_SVC_SNS_CLIENT), 32);
        setProperty("hall-lid-gpio", static_cast<unsigned long long>(LIUQIN_HALL_LID_GPIO), 32);
        setProperty("hall-tablet-mode-gpio", static_cast<unsigned long long>(LIUQIN_HALL_TABLET_MODE_GPIO), 32);
        publishLiveState();
    }

    void publishLiveState() {
        LiuqinSensorsBridgeStatus st{};
        if (liuqin_sensors_bridge_get_status(&st) != LIUQIN_SLPI_OK) {
            return;
        }
        setProperty("LiuqinOrientationDeg", static_cast<unsigned long long>(st.effective_orientation), 32);
        setProperty("LiuqinPanelRotationDeg", static_cast<unsigned long long>(st.panel_rotation_deg), 32);
        setProperty("LiuqinLogicalWidth", static_cast<unsigned long long>(st.logical_width), 32);
        setProperty("LiuqinLogicalHeight", static_cast<unsigned long long>(st.logical_height), 32);
        setProperty("LiuqinGravityFlat", st.is_flat ? kOSBooleanTrue : kOSBooleanFalse);
        setProperty("LiuqinRotationLocked", st.rotation_lock ? kOSBooleanTrue : kOSBooleanFalse);
        setProperty("LiuqinKeyboardDocked", st.keyboard_docked ? kOSBooleanTrue : kOSBooleanFalse);
        setProperty("LiuqinHallLidClosed", st.lid_closed ? kOSBooleanTrue : kOSBooleanFalse);
        setProperty("LiuqinPollingSuspended", st.polling_suspended ? kOSBooleanTrue : kOSBooleanFalse);
        setProperty("LiuqinAmbientLux", static_cast<unsigned long long>(st.ambient_lux), 32);
        setProperty("LiuqinAmbientMilliLux", static_cast<unsigned long long>(st.ambient_mlux), 32);
        setProperty("LiuqinAutoBrightnessEnabled",
                    st.auto_brightness_enabled ? kOSBooleanTrue : kOSBooleanFalse);
        setProperty("LiuqinAutoBrightnessU16", static_cast<unsigned long long>(st.auto_brightness_u16), 32);
    }

    IOReturn setProperties(OSObject *properties) override {
        OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
        if (!dict) {
            return kIOReturnBadArgument;
        }
        bool handled = false;
        bool bval = false;
        int32_t ival = 0;

        if (extractBool(dict->getObject("LiuqinRotationLock"), &bval)) {
            (void)liuqin_sensors_bridge_set_rotation_lock(bval);
            handled = true;
        }
        if (extractBool(dict->getObject("LiuqinKeyboardDocked"), &bval)) {
            (void)liuqin_sensors_bridge_set_keyboard_docked(bval);
            handled = true;
        }
        if (extractBool(dict->getObject("LiuqinHallLidClosed"), &bval)) {
            (void)liuqin_sensors_bridge_set_lid_closed(bval);
            handled = true;
        }
        if (extractBool(dict->getObject("LiuqinAutoBrightnessEnabled"), &bval)) {
            (void)liuqin_sensors_bridge_set_auto_brightness(bval);
            handled = true;
        }
        if (extractI32(dict->getObject("LiuqinAutoBrightnessBias"), &ival)) {
            (void)liuqin_sensors_bridge_set_brightness_bias(ival);
            handled = true;
        }
        if (handled) {
            publishLiveState();
            return kIOReturnSuccess;
        }
        return kIOReturnUnsupported;
    }

    void free() override {
        IOService::free();
    }
};

OSDefineMetaClassAndStructors(LiuqinSlpiSensorsService, IOService)

class LiuqinAuthStoreService : public IOService {
    OSDeclareDefaultStructors(LiuqinAuthStoreService)

public:
    void configureService() {
        setName("liuqin-auth-store");
        setProperty("compatible", "xiaomi,liuqin-apple-auth-store");
        setProperty("model", LIUQIN_AUTH_MAC_MODEL);
        setProperty("target-type", LIUQIN_AUTH_TARGET_TYPE);
        setProperty("target-sub-type", LIUQIN_AUTH_TARGET_SUB_TYPE);
        setProperty("LiuqinAuthStoreMagic", "LQAS");
        setProperty("LiuqinAuthStoreVersion", static_cast<unsigned long long>(LIUQIN_AUTH_STORE_VERSION), 32);
        setProperty("LiuqinAuthStoreRecordBytes",
                    static_cast<unsigned long long>(LIUQIN_AUTH_STORE_RECORD_BYTES), 32);
        publishIdentityAndMetadata();
    }

    void publishIdentityAndMetadata() {
        LiuqinAuthBridgeStatus st{};
        if (liuqin_auth_bridge_get_status(&st) != LIUQIN_AUTH_OK || !st.identity_valid) {
            return;
        }
        setProperty("IOPlatformSerialNumber", st.serial);
        setProperty("IOPlatformUUID", st.uuid_str);
        setProperty("MLB", st.mlb);
        if (OSData *romData = OSData::withBytes(st.rom, static_cast<unsigned int>(sizeof(st.rom)))) {
            setProperty("ROM", romData);
            romData->release();
        }
        setProperty("LiuqinAuthIdentitySource",
                    st.rom_from_wlan_mac ? "unique-chip-id+wlan-mac" : "unique-chip-id");
        setProperty("LiuqinAuthStoreSequence", static_cast<unsigned long long>(st.sequence), 64);
        setProperty("LiuqinAuthStoreActiveBank",
                    st.active_bank == LIUQIN_AUTH_BANK_B ? "B" : "A");
        setProperty("LiuqinAuthStoreSlotBitmap", static_cast<unsigned long long>(st.slot_bitmap), 32);
        setProperty("LiuqinAuthStoreDirty", st.nvram_dirty ? kOSBooleanTrue : kOSBooleanFalse);
        setProperty("LiuqinAuthStoreRecoveryTriggered",
                    st.recovery_triggered ? kOSBooleanTrue : kOSBooleanFalse);
    }

    void free() override {
        IOService::free();
    }
};

OSDefineMetaClassAndStructors(LiuqinAuthStoreService, IOService)

namespace {

LiuqinSlpiSensorsService *gSensorsService = nullptr;
LiuqinAuthStoreService   *gAuthService    = nullptr;

void refreshSensorsServiceIfPresent()
{
    LiuqinSlpiSensorsService *svc = __atomic_load_n(&gSensorsService, __ATOMIC_ACQUIRE);
    if (svc) {
        svc->publishLiveState();
    }
}

void refreshAuthServiceIfPresent()
{
    LiuqinAuthStoreService *svc = __atomic_load_n(&gAuthService, __ATOMIC_ACQUIRE);
    if (svc) {
        svc->publishIdentityAndMetadata();
    }
}

} // namespace

#endif // KERNEL

/* =========================================================================
 * Extern "C" Sensors Bridge API
 * ========================================================================= */

extern "C" {

LiuqinSlpiStatus liuqin_sensors_bridge_init(const LiuqinOrientationConfig *orient_cfg,
                                            const LiuqinAlsConfig *als_cfg)
{
#ifdef KERNEL
    ScopedDriverLock guard(driverLock());
#endif
    const LiuqinOrientationChangeFn savedOrientCb = gSensors.orientCb;
    const LiuqinAutoBrightnessFn    savedBrtCb    = gSensors.brtCb;
    void                           *savedCtx      = gSensors.cbCtx;

    memset(&gSensors, 0, sizeof(gSensors));
    LiuqinSlpiStatus st = liuqin_orient_init(&gSensors.orient, orient_cfg);
    if (st != LIUQIN_SLPI_OK) {
        return st;
    }
    st = liuqin_als_init(&gSensors.als, als_cfg);
    if (st != LIUQIN_SLPI_OK) {
        memset(&gSensors, 0, sizeof(gSensors));
        return st;
    }

    gSensors.orientCb    = savedOrientCb;
    gSensors.brtCb       = savedBrtCb;
    gSensors.cbCtx       = savedCtx;
    gSensors.initialized = true;
    return LIUQIN_SLPI_OK;
}

void liuqin_sensors_bridge_shutdown(void)
{
#ifdef KERNEL
    LiuqinSlpiSensorsService *svc = nullptr;
    {
        ScopedDriverLock guard(driverLock());
        svc = __atomic_exchange_n(&gSensorsService,
                                  static_cast<LiuqinSlpiSensorsService *>(nullptr),
                                  __ATOMIC_ACQ_REL);
        memset(&gSensors, 0, sizeof(gSensors));
    }
    if (svc) {
        svc->release();
    }
#else
    memset(&gSensors, 0, sizeof(gSensors));
#endif
}

void liuqin_sensors_bridge_set_callbacks(LiuqinOrientationChangeFn orient_cb,
                                         LiuqinAutoBrightnessFn brt_cb,
                                         void *ctx)
{
#ifdef KERNEL
    ScopedDriverLock guard(driverLock());
#endif
    gSensors.orientCb = orient_cb;
    gSensors.brtCb    = brt_cb;
    gSensors.cbCtx    = ctx;
}

LiuqinSlpiStatus liuqin_sensors_bridge_ingest_accel(int32_t ax_mg,
                                                    int32_t ay_mg,
                                                    int32_t az_mg,
                                                    uint64_t timestamp_ns)
{
    PendingSensorNotify notify{};
    LiuqinSlpiStatus st = LIUQIN_SLPI_OK;
    {
#ifdef KERNEL
        ScopedDriverLock guard(driverLock());
#endif
        if (!gSensors.initialized) {
            return LIUQIN_SLPI_ERR_STATE;
        }
        LiuqinOrientationStepResult res{};
        st = liuqin_orient_update(&gSensors.orient, ax_mg, ay_mg, az_mg, timestamp_ns, &res);
        if (st == LIUQIN_SLPI_OK && res.orientation_changed) {
            gSensors.orientEvents++;
            notify.hasOrient = true;
            notify.orient    = res.effective_orientation;
            notify.panelRot  = res.panel_rotation_deg;
            notify.logicalW  = res.logical_width;
            notify.logicalH  = res.logical_height;
            notify.orientCb  = gSensors.orientCb;
            notify.cbCtx     = gSensors.cbCtx;
        }
    }
    if (st == LIUQIN_SLPI_OK) {
        dispatchSensorNotify(notify);
#ifdef KERNEL
        if (notify.hasOrient) {
            refreshSensorsServiceIfPresent();
        }
#endif
    }
    return st;
}

LiuqinSlpiStatus liuqin_sensors_bridge_ingest_als(uint32_t mlux, uint64_t timestamp_ns)
{
    PendingSensorNotify notify{};
    LiuqinSlpiStatus st = LIUQIN_SLPI_OK;
    {
#ifdef KERNEL
        ScopedDriverLock guard(driverLock());
#endif
        if (!gSensors.initialized) {
            return LIUQIN_SLPI_ERR_STATE;
        }
        LiuqinAlsStepResult res{};
        st = liuqin_als_update(&gSensors.als, mlux, timestamp_ns, &res);
        if (st == LIUQIN_SLPI_OK && res.target_changed) {
            gSensors.brightnessEvents++;
            notify.hasBrightness = true;
            notify.targetU16     = res.target_u16;
            notify.filteredMlux  = res.filtered_mlux;
            notify.brtCb         = gSensors.brtCb;
            notify.cbCtx         = gSensors.cbCtx;
        }
    }
    if (st == LIUQIN_SLPI_OK) {
        dispatchSensorNotify(notify);
#ifdef KERNEL
        if (notify.hasBrightness) {
            refreshSensorsServiceIfPresent();
        }
#endif
    }
    return st;
}

LiuqinSlpiStatus liuqin_sensors_bridge_ingest_qmi(const uint8_t *buf, size_t len)
{
    LiuqinSlpiSample sample{};
    const LiuqinSlpiStatus dec = liuqin_slpi_decode_qmi_sample(buf, len, &sample);
    if (dec != LIUQIN_SLPI_OK) {
#ifdef KERNEL
        ScopedDriverLock guard(driverLock());
#endif
        if (gSensors.initialized) {
            gSensors.qmiRejected++;
        }
        return dec;
    }

    PendingSensorNotify notify{};
    LiuqinSlpiStatus st = LIUQIN_SLPI_OK;
    {
#ifdef KERNEL
        ScopedDriverLock guard(driverLock());
#endif
        if (!gSensors.initialized) {
            return LIUQIN_SLPI_ERR_STATE;
        }
        gSensors.qmiDecoded++;

        if (sample.sensor_type == LIUQIN_SLPI_SENSOR_ACCEL) {
            LiuqinOrientationStepResult res{};
            st = liuqin_orient_update(&gSensors.orient,
                                      sample.data.accel.ax_mg,
                                      sample.data.accel.ay_mg,
                                      sample.data.accel.az_mg,
                                      sample.timestamp_ns,
                                      &res);
            if (st == LIUQIN_SLPI_OK && res.orientation_changed) {
                gSensors.orientEvents++;
                notify.hasOrient = true;
                notify.orient    = res.effective_orientation;
                notify.panelRot  = res.panel_rotation_deg;
                notify.logicalW  = res.logical_width;
                notify.logicalH  = res.logical_height;
                notify.orientCb  = gSensors.orientCb;
                notify.cbCtx     = gSensors.cbCtx;
            }
        } else if (sample.sensor_type == LIUQIN_SLPI_SENSOR_GYRO) {
            if (!gSensors.orient.lid_closed) {
                gSensors.lastGyroX = sample.data.gyro.gx_mdps;
                gSensors.lastGyroY = sample.data.gyro.gy_mdps;
                gSensors.lastGyroZ = sample.data.gyro.gz_mdps;
            }
        } else if (sample.sensor_type == LIUQIN_SLPI_SENSOR_ALS) {
            LiuqinAlsStepResult res{};
            st = liuqin_als_update(&gSensors.als,
                                   sample.data.als.mlux,
                                   sample.timestamp_ns,
                                   &res);
            if (st == LIUQIN_SLPI_OK && res.target_changed) {
                gSensors.brightnessEvents++;
                notify.hasBrightness = true;
                notify.targetU16     = res.target_u16;
                notify.filteredMlux  = res.filtered_mlux;
                notify.brtCb         = gSensors.brtCb;
                notify.cbCtx         = gSensors.cbCtx;
            }
        }
    }

    if (st == LIUQIN_SLPI_OK) {
        dispatchSensorNotify(notify);
#ifdef KERNEL
        if (notify.hasOrient || notify.hasBrightness) {
            refreshSensorsServiceIfPresent();
        }
#endif
    }
    return st;
}

LiuqinSlpiStatus liuqin_sensors_bridge_set_rotation_lock(bool locked)
{
    PendingSensorNotify notify{};
    {
#ifdef KERNEL
        ScopedDriverLock guard(driverLock());
#endif
        if (!gSensors.initialized) {
            return LIUQIN_SLPI_ERR_STATE;
        }
        if (liuqin_orient_set_rotation_lock(&gSensors.orient, locked)) {
            gSensors.orientEvents++;
            notify.hasOrient = true;
            notify.orient    = gSensors.orient.effective_orientation;
            notify.panelRot  = liuqin_orient_to_panel_rotation(notify.orient);
            liuqin_orient_dimensions(notify.orient, &notify.logicalW, &notify.logicalH);
            notify.orientCb  = gSensors.orientCb;
            notify.cbCtx     = gSensors.cbCtx;
        }
    }
    dispatchSensorNotify(notify);
#ifdef KERNEL
    refreshSensorsServiceIfPresent();
#endif
    return LIUQIN_SLPI_OK;
}

LiuqinSlpiStatus liuqin_sensors_bridge_set_keyboard_docked(bool docked)
{
    PendingSensorNotify notify{};
    {
#ifdef KERNEL
        ScopedDriverLock guard(driverLock());
#endif
        if (!gSensors.initialized) {
            return LIUQIN_SLPI_ERR_STATE;
        }
        if (liuqin_orient_set_keyboard_docked(&gSensors.orient, docked)) {
            gSensors.orientEvents++;
            notify.hasOrient = true;
            notify.orient    = gSensors.orient.effective_orientation;
            notify.panelRot  = liuqin_orient_to_panel_rotation(notify.orient);
            liuqin_orient_dimensions(notify.orient, &notify.logicalW, &notify.logicalH);
            notify.orientCb  = gSensors.orientCb;
            notify.cbCtx     = gSensors.cbCtx;
        }
    }
    dispatchSensorNotify(notify);
#ifdef KERNEL
    refreshSensorsServiceIfPresent();
#endif
    return LIUQIN_SLPI_OK;
}

LiuqinSlpiStatus liuqin_sensors_bridge_set_lid_closed(bool closed)
{
    {
#ifdef KERNEL
        ScopedDriverLock guard(driverLock());
#endif
        if (!gSensors.initialized) {
            return LIUQIN_SLPI_ERR_STATE;
        }
        liuqin_orient_set_lid_closed(&gSensors.orient, closed);
        liuqin_als_set_lid_closed(&gSensors.als, closed);
    }
#ifdef KERNEL
    refreshSensorsServiceIfPresent();
#endif
    return LIUQIN_SLPI_OK;
}

LiuqinSlpiStatus liuqin_sensors_bridge_set_auto_brightness(bool enabled)
{
    {
#ifdef KERNEL
        ScopedDriverLock guard(driverLock());
#endif
        if (!gSensors.initialized) {
            return LIUQIN_SLPI_ERR_STATE;
        }
        liuqin_als_set_enabled(&gSensors.als, enabled);
    }
#ifdef KERNEL
    refreshSensorsServiceIfPresent();
#endif
    return LIUQIN_SLPI_OK;
}

LiuqinSlpiStatus liuqin_sensors_bridge_set_brightness_bias(int32_t bias_u16)
{
    PendingSensorNotify notify{};
    {
#ifdef KERNEL
        ScopedDriverLock guard(driverLock());
#endif
        if (!gSensors.initialized) {
            return LIUQIN_SLPI_ERR_STATE;
        }
        uint16_t target = 0u;
        if (liuqin_als_set_user_bias(&gSensors.als, bias_u16, &target) &&
            gSensors.als.enabled && !gSensors.als.lid_closed) {
            gSensors.brightnessEvents++;
            notify.hasBrightness = true;
            notify.targetU16     = target;
            notify.filteredMlux  = gSensors.als.filt_mlux;
            notify.brtCb         = gSensors.brtCb;
            notify.cbCtx         = gSensors.cbCtx;
        }
    }
    dispatchSensorNotify(notify);
#ifdef KERNEL
    refreshSensorsServiceIfPresent();
#endif
    return LIUQIN_SLPI_OK;
}

LiuqinSlpiStatus liuqin_sensors_bridge_get_status(LiuqinSensorsBridgeStatus *out_status)
{
    if (!out_status) {
        return LIUQIN_SLPI_ERR_NULL;
    }
#ifdef KERNEL
    ScopedDriverLock guard(driverLock());
#endif
    if (!gSensors.initialized) {
        memset(out_status, 0, sizeof(*out_status));
        return LIUQIN_SLPI_ERR_STATE;
    }
    fillSensorsStatusLocked(&gSensors, out_status);
    return LIUQIN_SLPI_OK;
}

/* =========================================================================
 * Extern "C" AppleAuthStore Bridge API
 * ========================================================================= */

LiuqinAuthStatus liuqin_auth_bridge_init(const LiuqinAuthEntropy *entropy)
{
    if (!entropy) {
        return LIUQIN_AUTH_ERR_NULL;
    }
    LiuqinAuthIdentity id{};
    LiuqinAuthStatus st = liuqin_auth_derive_identity(entropy, &id);
    if (st != LIUQIN_AUTH_OK) {
        return st;
    }
    LiuqinAuthStoreRecord rec{};
    st = liuqin_auth_store_init(&rec, &id);
    if (st != LIUQIN_AUTH_OK) {
        return st;
    }

    {
#ifdef KERNEL
        ScopedDriverLock guard(driverLock());
#endif
        secureZeroLocal(&gAuth, sizeof(gAuth));
        gAuth.identity      = id;
        gAuth.store         = rec;
        gAuth.activeBank    = LIUQIN_AUTH_BANK_A;
        gAuth.nextWriteBank = LIUQIN_AUTH_BANK_B;
        gAuth.nvramLoaded   = false;
        gAuth.nvramDirty    = false;
        gAuth.initialized   = true;
    }
    secureZeroLocal(&rec, sizeof(rec));
#ifdef KERNEL
    refreshAuthServiceIfPresent();
#endif
    return LIUQIN_AUTH_OK;
}

void liuqin_auth_bridge_shutdown(void)
{
#ifdef KERNEL
    LiuqinAuthStoreService *svc = nullptr;
    {
        ScopedDriverLock guard(driverLock());
        svc = __atomic_exchange_n(&gAuthService,
                                  static_cast<LiuqinAuthStoreService *>(nullptr),
                                  __ATOMIC_ACQ_REL);
        secureZeroLocal(&gAuth, sizeof(gAuth));
    }
    if (svc) {
        svc->release();
    }
#else
    secureZeroLocal(&gAuth, sizeof(gAuth));
#endif
}

LiuqinAuthStatus liuqin_auth_bridge_get_identity(LiuqinAuthIdentity *out_id)
{
    if (!out_id) {
        return LIUQIN_AUTH_ERR_NULL;
    }
#ifdef KERNEL
    ScopedDriverLock guard(driverLock());
#endif
    if (!gAuth.initialized || !gAuth.identity.valid) {
        memset(out_id, 0, sizeof(*out_id));
        return LIUQIN_AUTH_ERR_STATE;
    }
    *out_id = gAuth.identity;
    return LIUQIN_AUTH_OK;
}

LiuqinAuthStatus liuqin_auth_bridge_load_nvram_ab(const uint8_t *copy_a,
                                                  size_t len_a,
                                                  const uint8_t *copy_b,
                                                  size_t len_b,
                                                  LiuqinAuthAbSelect *out_sel)
{
    LiuqinAuthStoreRecord loaded{};
    LiuqinAuthAbSelect sel{};
    const LiuqinAuthStatus st = liuqin_auth_store_load_ab(copy_a, len_a, copy_b, len_b, &loaded, &sel);
    if (out_sel) {
        *out_sel = sel;
    }
    if (st != LIUQIN_AUTH_OK) {
        return st;
    }

    {
#ifdef KERNEL
        ScopedDriverLock guard(driverLock());
#endif
        if (!gAuth.initialized || !gAuth.identity.valid) {
            secureZeroLocal(&loaded, sizeof(loaded));
            return LIUQIN_AUTH_ERR_STATE;
        }
        /* Reject NVRAM blobs bound to a different hardware device identity. */
        if ((loaded.flags & LIUQIN_AUTH_REC_FLAG_IDENTITY_BOUND) != 0u &&
            !liuqin_auth_store_matches_identity(&loaded, &gAuth.identity)) {
            secureZeroLocal(&loaded, sizeof(loaded));
            return LIUQIN_AUTH_ERR_BAD_BOARD;
        }
        gAuth.store             = loaded;
        gAuth.activeBank        = sel.selected_bank;
        gAuth.nextWriteBank     = sel.next_write_bank;
        gAuth.nvramLoaded       = true;
        gAuth.nvramDirty        = sel.other_corrupt; /* Heal corrupt alternate copy on next commit */
        gAuth.recoveryTriggered = sel.other_corrupt;
    }
    secureZeroLocal(&loaded, sizeof(loaded));
#ifdef KERNEL
    refreshAuthServiceIfPresent();
#endif
    return LIUQIN_AUTH_OK;
}

LiuqinAuthStatus liuqin_auth_bridge_put_slot(LiuqinAuthSlotId slot,
                                             const uint8_t *data,
                                             size_t len,
                                             uint16_t flags,
                                             uint64_t epoch)
{
    LiuqinAuthStatus st = LIUQIN_AUTH_OK;
    {
#ifdef KERNEL
        ScopedDriverLock guard(driverLock());
#endif
        if (!gAuth.initialized) {
            return LIUQIN_AUTH_ERR_STATE;
        }
        st = liuqin_auth_store_set_slot(&gAuth.store, slot, data, len, flags, epoch);
        if (st == LIUQIN_AUTH_OK) {
            gAuth.nvramDirty = true;
        }
    }
#ifdef KERNEL
    if (st == LIUQIN_AUTH_OK) {
        refreshAuthServiceIfPresent();
    }
#endif
    return st;
}

LiuqinAuthStatus liuqin_auth_bridge_get_slot(LiuqinAuthSlotId slot,
                                             uint8_t *out_buf,
                                             size_t out_cap,
                                             size_t *out_len,
                                             uint16_t *out_flags)
{
#ifdef KERNEL
    ScopedDriverLock guard(driverLock());
#endif
    if (!gAuth.initialized) {
        if (out_len) *out_len = 0u;
        return LIUQIN_AUTH_ERR_STATE;
    }
    return liuqin_auth_store_get_slot(&gAuth.store, slot, out_buf, out_cap, out_len, out_flags);
}

LiuqinAuthStatus liuqin_auth_bridge_clear_slot(LiuqinAuthSlotId slot)
{
    LiuqinAuthStatus st = LIUQIN_AUTH_OK;
    {
#ifdef KERNEL
        ScopedDriverLock guard(driverLock());
#endif
        if (!gAuth.initialized) {
            return LIUQIN_AUTH_ERR_STATE;
        }
        st = liuqin_auth_store_clear_slot(&gAuth.store, slot);
        if (st == LIUQIN_AUTH_OK) {
            gAuth.nvramDirty = true;
        }
    }
#ifdef KERNEL
    if (st == LIUQIN_AUTH_OK) {
        refreshAuthServiceIfPresent();
    }
#endif
    return st;
}

LiuqinAuthStatus liuqin_auth_bridge_commit_nvram(uint8_t *out_buf,
                                                 size_t out_len,
                                                 uint8_t *out_target_bank)
{
    if (!out_buf) {
        return LIUQIN_AUTH_ERR_NULL;
    }
    LiuqinAuthStatus st = LIUQIN_AUTH_OK;
    uint8_t target = LIUQIN_AUTH_BANK_A;
    {
#ifdef KERNEL
        ScopedDriverLock guard(driverLock());
#endif
        if (!gAuth.initialized) {
            return LIUQIN_AUTH_ERR_STATE;
        }
        st = liuqin_auth_store_serialize(&gAuth.store, out_buf, out_len);
        if (st == LIUQIN_AUTH_OK) {
            target              = gAuth.nextWriteBank;
            gAuth.activeBank    = target;
            gAuth.nextWriteBank = (target == LIUQIN_AUTH_BANK_A)
                                      ? LIUQIN_AUTH_BANK_B
                                      : LIUQIN_AUTH_BANK_A;
            gAuth.nvramLoaded   = true;
            gAuth.nvramDirty    = false;
        }
    }
    if (st == LIUQIN_AUTH_OK) {
        if (out_target_bank) {
            *out_target_bank = target;
        }
#ifdef KERNEL
        refreshAuthServiceIfPresent();
#endif
    }
    return st;
}

LiuqinAuthStatus liuqin_auth_bridge_get_status(LiuqinAuthBridgeStatus *out_status)
{
    if (!out_status) {
        return LIUQIN_AUTH_ERR_NULL;
    }
#ifdef KERNEL
    ScopedDriverLock guard(driverLock());
#endif
    if (!gAuth.initialized) {
        memset(out_status, 0, sizeof(*out_status));
        return LIUQIN_AUTH_ERR_STATE;
    }
    fillAuthStatusLocked(&gAuth, out_status);
    return LIUQIN_AUTH_OK;
}

#ifdef KERNEL

void liuqin_sensors_auth_start_services(void)
{
    /* 1. Start SLPI auto-rotation + ALS sensors service ("liuqin-sensors"). */
    if (liuqin_sensors_bridge_init(nullptr, nullptr) == LIUQIN_SLPI_OK) {
        uint32_t rotLockArg = 0u;
        if (PE_parse_boot_argn("liuqin-rot-lock", &rotLockArg, sizeof(rotLockArg)) && rotLockArg != 0u) {
            (void)liuqin_sensors_bridge_set_rotation_lock(true);
        }
        if (__atomic_load_n(&gSensorsService, __ATOMIC_ACQUIRE) == nullptr) {
            LiuqinSlpiSensorsService *svc = OSTypeAlloc(LiuqinSlpiSensorsService);
            if (svc) {
                if (svc->init()) {
                    svc->configureService();
                    LiuqinSlpiSensorsService *expected = nullptr;
                    if (__atomic_compare_exchange_n(&gSensorsService, &expected, svc, false,
                                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                        svc->registerService();
                        IOLog("LQ103 SLPI_SENSORS ready slpi_mem=0x%llx orient=0\n",
                              static_cast<unsigned long long>(LIUQIN_SLPI_MEM_BASE));
                    } else {
                        svc->release();
                    }
                } else {
                    svc->release();
                }
            }
        }
    }

    /* 2. Derive deterministic Mac17,11 identity strictly from non-volatile DT entropy
     *    (/chosen/unique-chip-id + optional persistent Wi-Fi MAC). Never uses volatile seeds. */
    if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
        OSData *chipId  = OSDynamicCast(OSData, chosen->getProperty("unique-chip-id"));
        OSData *wifiMac = OSDynamicCast(OSData, chosen->getProperty("mac-address-wifi0"));
        if (chipId && chipId->getLength() >= LIUQIN_AUTH_MIN_CHIP_ID_BYTES) {
            LiuqinAuthEntropy ent{};
            ent.unique_chip_id     = static_cast<const uint8_t *>(chipId->getBytesNoCopy());
            ent.unique_chip_id_len = static_cast<size_t>(chipId->getLength());
            if (wifiMac && wifiMac->getLength() >= LIUQIN_AUTH_ROM_LEN) {
                const uint8_t *macPtr = static_cast<const uint8_t *>(wifiMac->getBytesNoCopy());
                uint8_t validated[6]{};
                if (liuqin_auth_parse_wlan_mac(macPtr, static_cast<size_t>(wifiMac->getLength()), validated)) {
                    ent.wlan_mac_blob     = macPtr;
                    ent.wlan_mac_blob_len = static_cast<size_t>(wifiMac->getLength());
                }
            }
            if (liuqin_auth_bridge_init(&ent) == LIUQIN_AUTH_OK &&
                __atomic_load_n(&gAuthService, __ATOMIC_ACQUIRE) == nullptr) {
                LiuqinAuthStoreService *authSvc = OSTypeAlloc(LiuqinAuthStoreService);
                if (authSvc) {
                    if (authSvc->init()) {
                        authSvc->configureService();
                        LiuqinAuthStoreService *expected = nullptr;
                        if (__atomic_compare_exchange_n(&gAuthService, &expected, authSvc, false,
                                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                            authSvc->registerService();
                            LiuqinAuthBridgeStatus st{};
                            (void)liuqin_auth_bridge_get_status(&st);
                            IOLog("LQ103 AUTH_STORE ready model=%s serial=%s rom_src=%s\n",
                                  st.mac_model,
                                  st.serial,
                                  st.rom_from_wlan_mac ? "wlan_mac" : "chip_id");
                        } else {
                            authSvc->release();
                        }
                    } else {
                        authSvc->release();
                    }
                }
            }
        }
        chosen->release();
    }
}

#endif // KERNEL

} // extern "C"
