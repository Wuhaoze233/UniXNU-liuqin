// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi Pad 6 Pro (liuqin, SM8475) Phase 3 Native Display & KTZ8866 Backlight Bridge.
//
// Bridges macOS native IODisplayParameters (brightness slider 0..1024 / 0..65535),
// HiDPI virtual scaling mode selection, and 60/120/144 Hz refresh-rate switching to
// LiuqinDisplayPipeline (CIE-1931 LUT + smooth frame ramp + thermal/low-power caps)
// and forwards Kinetic KTZ8866 11-bit level writes to weak-imported
// liuqin_backlight_set_level() (or a registered direct state hook).
//
// Uses ONLY standard XNU Kernel.framework headers under #ifdef KERNEL so it compiles
// cleanly under arm64e-apple-ios27.0 (-mkernel -Werror) as well as Linux C++17 host tests.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "LiuqinDisplayPipeline.h"

#ifdef KERNEL
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#endif

#if defined(__APPLE__)
#define LIUQIN_WEAK_IMPORT __attribute__((weak_import))
#else
#define LIUQIN_WEAK_IMPORT __attribute__((weak))
#endif

extern "C" {
void liuqin_backlight_set_level(uint32_t level) LIUQIN_WEAK_IMPORT;
void liuqin_backlight_set_blank(bool blank) LIUQIN_WEAK_IMPORT;
}

namespace {

struct BridgeState {
    bool                       initialized = false;
    LiuqinBrightnessController brightness{};
    uint32_t                   hidpiModeIndex = 1u; /* Default: 1440x900 @2x Retina */
    uint32_t                   refreshHz = LIUQIN_REFRESH_DEFAULT_HZ;
    uint32_t                   timingId = LIUQIN_TIMING_ID_120HZ;
    uint8_t                    lastLsb = 0u;
    uint8_t                    lastMsb = 0u;
    uint64_t                   hwWriteCount = 0ULL;
    LiuqinBacklightHwWriteFn   hwWriteHook = nullptr;
    LiuqinBacklightHwBlankFn   hwBlankHook = nullptr;
    void                      *hwHookCtx = nullptr;
};

#ifdef KERNEL

IOLock *gBridgeLock = nullptr;

IOLock *bridgeLock()
{
    IOLock *l = __atomic_load_n(&gBridgeLock, __ATOMIC_ACQUIRE);
    if (l) {
        return l;
    }
    IOLock *cand = IOLockAlloc();
    if (!cand) {
        return nullptr;
    }
    if (!__atomic_compare_exchange_n(&gBridgeLock, &l, cand, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        IOLockFree(cand);
        return l;
    }
    return cand;
}

class ScopedBridgeLock {
    IOLock *lock_;
public:
    explicit ScopedBridgeLock(IOLock *l) : lock_(l) {
        if (lock_) {
            IOLockLock(lock_);
        }
    }
    ~ScopedBridgeLock() {
        if (lock_) {
            IOLockUnlock(lock_);
        }
    }
};

#endif // KERNEL

BridgeState gBridgeStorage{};
BridgeState * const gBridge = &gBridgeStorage;

struct PendingDispatch {
    bool                     hasWrite = false;
    bool                     hasBlank = false;
    bool                     blankVal = false;
    LiuqinKtz8866Regs        regs{};
    LiuqinBacklightHwWriteFn writeHook = nullptr;
    LiuqinBacklightHwBlankFn blankHook = nullptr;
    void                    *hookCtx = nullptr;
};

void recordAndPrepareWrite(BridgeState *st,
                           const LiuqinKtz8866Regs &regs,
                           PendingDispatch *out)
{
    st->lastLsb = regs.lsb;
    st->lastMsb = regs.msb;
    st->hwWriteCount++;
    out->hasWrite  = true;
    out->regs      = regs;
    out->writeHook = st->hwWriteHook;
    out->hookCtx   = st->hwHookCtx;
}

void executeDispatch(const PendingDispatch &disp)
{
    if (disp.hasBlank) {
        if (disp.blankHook) {
            disp.blankHook(disp.blankVal, disp.hookCtx);
        } else if (liuqin_backlight_set_blank != nullptr) {
            liuqin_backlight_set_blank(disp.blankVal);
        }
    }
    if (disp.hasWrite) {
        if (disp.writeHook) {
            disp.writeHook(disp.regs.level, disp.regs.lsb, disp.regs.msb, disp.hookCtx);
        } else if (liuqin_backlight_set_level != nullptr) {
            liuqin_backlight_set_level(disp.regs.level);
        }
    }
}

void fillStatusLocked(const BridgeState *st, LiuqinDisplayBridgeStatus *out)
{
    memset(out, 0, sizeof(*out));
    if (!st || !st->initialized) {
        return;
    }
    const LiuqinHidpiMode *mode = liuqin_hidpi_get_mode(st->hidpiModeIndex);
    if (!mode) {
        mode = liuqin_hidpi_default_mode();
    }
    out->initialized       = true;
    out->blanked           = st->brightness.blanked;
    out->low_power_enabled = st->brightness.low_power_enabled;
    out->ramping           = liuqin_brightness_is_ramping(&st->brightness);
    out->user_u16          = st->brightness.user_u16;
    out->user_1024         = ((uint32_t)st->brightness.user_u16 * LIUQIN_BRIGHTNESS_MAX_1024 +
                              (LIUQIN_BRIGHTNESS_MAX_U16 / 2u)) /
                             LIUQIN_BRIGHTNESS_MAX_U16;
    out->current_hw_level  = st->brightness.current_hw;
    out->target_hw_level   = st->brightness.effective_target_hw;
    out->thermal_cap_hw    = st->brightness.thermal_cap_hw;
    out->last_lsb          = st->lastLsb;
    out->last_msb          = st->lastMsb;
    out->hidpi_mode_index  = mode->mode_id;
    out->logical_width     = mode->logical_width;
    out->logical_height    = mode->logical_height;
    out->scale_factor      = mode->scale_factor;
    out->refresh_hz        = st->refreshHz;
    out->timing_id         = st->timingId;
    out->hw_write_count    = st->hwWriteCount;
}

} // namespace

#ifdef KERNEL

class LiuqinDisplayBacklightService : public IOService {
    OSDeclareDefaultStructors(LiuqinDisplayBacklightService)

    static bool dictPutU32(OSDictionary *dict, const char *key, uint32_t value) {
        OSNumber *num = OSNumber::withNumber(static_cast<unsigned long long>(value), 32);
        const bool ok = num && dict->setObject(key, num);
        OSSafeReleaseNULL(num);
        return ok;
    }

    static bool dictPutString(OSDictionary *dict, const char *key, const char *value) {
        OSString *str = OSString::withCString(value);
        const bool ok = str && dict->setObject(key, str);
        OSSafeReleaseNULL(str);
        return ok;
    }

    static OSDictionary *makeParamRange(uint32_t minVal, uint32_t maxVal, uint32_t curVal) {
        OSDictionary *d = OSDictionary::withCapacity(3);
        if (!d) {
            return nullptr;
        }
        if (!dictPutU32(d, "min", minVal) ||
            !dictPutU32(d, "max", maxVal) ||
            !dictPutU32(d, "value", curVal)) {
            d->release();
            return nullptr;
        }
        return d;
    }

    static bool extractU32Param(OSObject *obj, uint32_t *outVal) {
        if (!obj || !outVal) {
            return false;
        }
        if (OSNumber *num = OSDynamicCast(OSNumber, obj)) {
            *outVal = num->unsigned32BitValue();
            return true;
        }
        if (OSDictionary *sub = OSDynamicCast(OSDictionary, obj)) {
            if (OSNumber *val = OSDynamicCast(OSNumber, sub->getObject("value"))) {
                *outVal = val->unsigned32BitValue();
                return true;
            }
        }
        return false;
    }

    static bool extractBoolParam(OSObject *obj, bool *outVal) {
        if (!obj || !outVal) {
            return false;
        }
        if (OSBoolean *b = OSDynamicCast(OSBoolean, obj)) {
            *outVal = b->getValue();
            return true;
        }
        if (OSNumber *num = OSDynamicCast(OSNumber, obj)) {
            *outVal = (num->unsigned32BitValue() != 0u);
            return true;
        }
        return false;
    }

    IOReturn applyPropertyDict(OSDictionary *dict) {
        if (!dict) {
            return kIOReturnBadArgument;
        }
        bool handled = false;
        uint32_t rampFrames = 0u;
        if (OSNumber *rf = OSDynamicCast(OSNumber, dict->getObject("ramp-frames"))) {
            const uint32_t raw = rf->unsigned32BitValue();
            rampFrames = (raw > 240u) ? 240u : raw;
        }

        if (OSDictionary *nested = OSDynamicCast(OSDictionary, dict->getObject("IODisplayParameters"))) {
            const IOReturn subRet = applyPropertyDict(nested);
            if (subRet != kIOReturnSuccess && subRet != kIOReturnUnsupported) {
                return subRet;
            }
            if (subRet == kIOReturnSuccess) {
                handled = true;
            }
        }

        uint32_t u32val = 0u;
        if (extractU32Param(dict->getObject("brightness"), &u32val)) {
            if (liuqin_display_bridge_set_brightness_1024(u32val, static_cast<uint16_t>(rampFrames)) != LIUQIN_DISP_OK) {
                return kIOReturnBadArgument;
            }
            handled = true;
        }

        if (extractU32Param(dict->getObject("linear-brightness"), &u32val)) {
            const uint16_t clamped = (u32val > LIUQIN_BRIGHTNESS_MAX_U16)
                                         ? static_cast<uint16_t>(LIUQIN_BRIGHTNESS_MAX_U16)
                                         : static_cast<uint16_t>(u32val);
            if (liuqin_display_bridge_set_brightness_u16(clamped, static_cast<uint16_t>(rampFrames)) != LIUQIN_DISP_OK) {
                return kIOReturnBadArgument;
            }
            handled = true;
        }

        if (extractU32Param(dict->getObject("LiuqinHiDPIModeIndex"), &u32val)) {
            if (liuqin_display_bridge_select_hidpi_mode(u32val) != LIUQIN_DISP_OK) {
                return kIOReturnBadArgument;
            }
            handled = true;
        }

        if (extractU32Param(dict->getObject("LiuqinRefreshHz"), &u32val)) {
            if (liuqin_display_bridge_set_refresh_hz(u32val) != LIUQIN_DISP_OK) {
                return kIOReturnUnsupported;
            }
            handled = true;
        }

        if (extractU32Param(dict->getObject("LiuqinThermalCap"), &u32val)) {
            const uint16_t cap = (u32val > LIUQIN_KTZ8866_MAX_LEVEL)
                                     ? static_cast<uint16_t>(LIUQIN_KTZ8866_MAX_LEVEL)
                                     : static_cast<uint16_t>(u32val);
            if (liuqin_display_bridge_set_thermal_cap(cap, static_cast<uint16_t>(rampFrames)) != LIUQIN_DISP_OK) {
                return kIOReturnBadArgument;
            }
            handled = true;
        }

        bool bval = false;
        if (extractBoolParam(dict->getObject("LiuqinBlank"), &bval)) {
            if (liuqin_display_bridge_set_blank(bval, static_cast<uint16_t>(rampFrames)) != LIUQIN_DISP_OK) {
                return kIOReturnBadArgument;
            }
            handled = true;
        }

        if (extractBoolParam(dict->getObject("LiuqinLowPower"), &bval)) {
            const uint16_t lpCap = (LIUQIN_KTZ8866_MAX_LEVEL * 70u) / 100u;
            if (liuqin_display_bridge_set_low_power(bval, lpCap, static_cast<uint16_t>(rampFrames)) != LIUQIN_DISP_OK) {
                return kIOReturnBadArgument;
            }
            handled = true;
        }

        if (dict->getObject("commit") != nullptr) {
            /* Flush any remaining ramp ticks synchronously if requested by WindowServer */
            while (liuqin_display_bridge_tick_vsync()) {
                /* advance until converged */
            }
            handled = true;
        }

        return handled ? kIOReturnSuccess : kIOReturnUnsupported;
    }

public:
    void configureService() {
        setName("LiuqinDisplayBacklight");
        setProperty("model", "Xiaomi Pad 6 Pro");
        setProperty("compatible", "xiaomi,liuqin-display-backlight");
        setProperty("backlight-ic", "kinetic,ktz8866");
        setProperty("backlight-bus", "i2c1@0x984000");
        setProperty("backlight-addr", static_cast<unsigned long long>(LIUQIN_KTZ8866_I2C_ADDR), 32);
        setProperty("panel-width", static_cast<unsigned long long>(LIUQIN_PANEL_PORTRAIT_W), 32);
        setProperty("panel-height", static_cast<unsigned long long>(LIUQIN_PANEL_PORTRAIT_H), 32);
        setProperty("panel-dpi", static_cast<unsigned long long>(LIUQIN_PANEL_DPI), 32);
        publishStaticCapabilities();
        publishLiveParameters();
    }

    void publishStaticCapabilities() {
        if (OSArray *modes = OSArray::withCapacity(LIUQIN_HIDPI_MODE_COUNT)) {
            for (uint32_t i = 0u; i < LIUQIN_HIDPI_MODE_COUNT; ++i) {
                const LiuqinHidpiMode *m = liuqin_hidpi_get_mode(i);
                if (!m) {
                    continue;
                }
                if (OSDictionary *entry = OSDictionary::withCapacity(6)) {
                    dictPutU32(entry, "ModeID", m->mode_id);
                    dictPutU32(entry, "LogicalWidth", m->logical_width);
                    dictPutU32(entry, "LogicalHeight", m->logical_height);
                    dictPutU32(entry, "BackingWidth", m->backing_width);
                    dictPutU32(entry, "BackingHeight", m->backing_height);
                    dictPutU32(entry, "ScaleFactor", m->scale_factor);
                    dictPutString(entry, "Label", m->label);
                    modes->setObject(entry);
                    entry->release();
                }
            }
            setProperty("LiuqinHiDPIModes", modes);
            modes->release();
        }

        if (OSArray *rates = OSArray::withCapacity(LIUQIN_REFRESH_PROFILE_COUNT)) {
            static const uint32_t kRates[LIUQIN_REFRESH_PROFILE_COUNT] = { 60u, 120u, 144u };
            for (uint32_t i = 0u; i < LIUQIN_REFRESH_PROFILE_COUNT; ++i) {
                if (OSNumber *n = OSNumber::withNumber(static_cast<unsigned long long>(kRates[i]), 32)) {
                    rates->setObject(n);
                    n->release();
                }
            }
            setProperty("LiuqinSupportedRefreshRates", rates);
            rates->release();
        }
    }

    void publishLiveParameters() {
        LiuqinDisplayBridgeStatus st{};
        if (liuqin_display_bridge_get_status(&st) != LIUQIN_DISP_OK) {
            return;
        }

        if (OSDictionary *params = OSDictionary::withCapacity(4)) {
            OSDictionary *brt = makeParamRange(0u, LIUQIN_BRIGHTNESS_MAX_1024, st.user_1024);
            OSDictionary *lin = makeParamRange(0u, LIUQIN_BRIGHTNESS_MAX_U16, st.user_u16);
            OSDictionary *ktz = makeParamRange(0u, LIUQIN_KTZ8866_MAX_LEVEL, st.current_hw_level);
            OSDictionary *cmt = OSDictionary::withCapacity(1);
            if (cmt) {
                dictPutU32(cmt, "reg", 0u);
            }
            if (brt) { params->setObject("brightness", brt); brt->release(); }
            if (lin) { params->setObject("linear-brightness", lin); lin->release(); }
            if (ktz) { params->setObject("ktz8866-level", ktz); ktz->release(); }
            if (cmt) { params->setObject("commit", cmt); cmt->release(); }
            setProperty("IODisplayParameters", params);
            params->release();
        }

        setProperty("LiuqinActiveHiDPIMode", static_cast<unsigned long long>(st.hidpi_mode_index), 32);
        setProperty("LiuqinLogicalWidth", static_cast<unsigned long long>(st.logical_width), 32);
        setProperty("LiuqinLogicalHeight", static_cast<unsigned long long>(st.logical_height), 32);
        setProperty("LiuqinScaleFactor", static_cast<unsigned long long>(st.scale_factor), 32);
        setProperty("LiuqinRefreshHz", static_cast<unsigned long long>(st.refresh_hz), 32);
        setProperty("LiuqinTimingModeID", static_cast<unsigned long long>(st.timing_id), 32);
        setProperty("LiuqinThermalCap", static_cast<unsigned long long>(st.thermal_cap_hw), 32);
        setProperty("LiuqinBlanked", st.blanked ? kOSBooleanTrue : kOSBooleanFalse);
        setProperty("LiuqinLowPower", st.low_power_enabled ? kOSBooleanTrue : kOSBooleanFalse);
    }

    IOReturn setProperties(OSObject *properties) override {
        OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
        if (!dict) {
            return kIOReturnBadArgument;
        }
        const IOReturn ret = applyPropertyDict(dict);
        if (ret == kIOReturnSuccess) {
            publishLiveParameters();
        }
        return ret;
    }

    void free() override {
        IOService::free();
    }
};

OSDefineMetaClassAndStructors(LiuqinDisplayBacklightService, IOService)

namespace {

LiuqinDisplayBacklightService *gDisplayService = nullptr;

void publishServiceParametersIfPresent()
{
    LiuqinDisplayBacklightService *svc = __atomic_load_n(&gDisplayService, __ATOMIC_ACQUIRE);
    if (svc) {
        svc->publishLiveParameters();
    }
}

} // namespace

#endif // KERNEL

extern "C" {

LiuqinDisplayStatus liuqin_display_bridge_init(uint16_t initial_ktz_level,
                                               uint32_t initial_refresh_hz)
{
    const LiuqinRefreshProfile *prof = liuqin_display_get_refresh_profile(initial_refresh_hz);
    if (!prof) {
        return LIUQIN_DISP_ERR_UNSUPPORTED;
    }

#ifdef KERNEL
    ScopedBridgeLock guard(bridgeLock());
#endif

    BridgeState *st = gBridge;
    const LiuqinBacklightHwWriteFn savedWrite = st->hwWriteHook;
    const LiuqinBacklightHwBlankFn savedBlank = st->hwBlankHook;
    void *savedCtx = st->hwHookCtx;

    *st = BridgeState{};
    st->hwWriteHook = savedWrite;
    st->hwBlankHook = savedBlank;
    st->hwHookCtx   = savedCtx;

    liuqin_brightness_init(&st->brightness, initial_ktz_level);
    LiuqinKtz8866Regs initRegs{};
    liuqin_ktz8866_pack_regs(st->brightness.current_hw, &initRegs);
    st->lastLsb        = initRegs.lsb;
    st->lastMsb        = initRegs.msb;
    st->hidpiModeIndex = liuqin_hidpi_default_mode()->mode_id;
    st->refreshHz      = prof->refresh_hz;
    st->timingId       = prof->timing_id;
    st->initialized    = true;

#ifdef KERNEL
    unsigned bootVsync = 0u;
    if (PE_parse_boot_argn("vsync", &bootVsync, sizeof(bootVsync))) {
        if (const LiuqinRefreshProfile *bootProf = liuqin_display_get_refresh_profile(bootVsync)) {
            st->refreshHz = bootProf->refresh_hz;
            st->timingId  = bootProf->timing_id;
        }
    }
#endif

    return LIUQIN_DISP_OK;
}

void liuqin_display_bridge_shutdown(void)
{
#ifdef KERNEL
    LiuqinDisplayBacklightService *svc = nullptr;
    {
        ScopedBridgeLock guard(bridgeLock());
        svc = __atomic_exchange_n(&gDisplayService, static_cast<LiuqinDisplayBacklightService *>(nullptr), __ATOMIC_ACQ_REL);
        *gBridge = BridgeState{};
    }
    if (svc) {
        svc->release();
    }
#else
    *gBridge = BridgeState{};
#endif
}

void liuqin_display_bridge_set_hw_hook(LiuqinBacklightHwWriteFn write_fn,
                                       LiuqinBacklightHwBlankFn blank_fn,
                                       void *ctx)
{
#ifdef KERNEL
    ScopedBridgeLock guard(bridgeLock());
#endif
    gBridge->hwWriteHook = write_fn;
    gBridge->hwBlankHook = blank_fn;
    gBridge->hwHookCtx   = ctx;
}

LiuqinDisplayStatus liuqin_display_bridge_set_brightness_1024(uint32_t value_1024,
                                                              uint16_t ramp_frames)
{
    PendingDispatch disp{};
    LiuqinDisplayStatus status = LIUQIN_DISP_OK;
    {
#ifdef KERNEL
        ScopedBridgeLock guard(bridgeLock());
#endif
        if (!gBridge->initialized) {
            return LIUQIN_DISP_ERR_STATE;
        }
        const uint16_t prev = gBridge->brightness.current_hw;
        LiuqinKtz8866Regs regs{};
        status = liuqin_brightness_set_target_1024(&gBridge->brightness, value_1024, ramp_frames, &regs);
        if (status == LIUQIN_DISP_OK && !gBridge->brightness.blanked &&
            (ramp_frames == 0u || regs.level != prev)) {
            recordAndPrepareWrite(gBridge, regs, &disp);
        }
    }
    if (status == LIUQIN_DISP_OK) {
        executeDispatch(disp);
#ifdef KERNEL
        publishServiceParametersIfPresent();
#endif
    }
    return status;
}

LiuqinDisplayStatus liuqin_display_bridge_set_brightness_u16(uint16_t value_u16,
                                                             uint16_t ramp_frames)
{
    PendingDispatch disp{};
    LiuqinDisplayStatus status = LIUQIN_DISP_OK;
    {
#ifdef KERNEL
        ScopedBridgeLock guard(bridgeLock());
#endif
        if (!gBridge->initialized) {
            return LIUQIN_DISP_ERR_STATE;
        }
        const uint16_t prev = gBridge->brightness.current_hw;
        LiuqinKtz8866Regs regs{};
        status = liuqin_brightness_set_target_u16(&gBridge->brightness, value_u16, ramp_frames, &regs);
        if (status == LIUQIN_DISP_OK && !gBridge->brightness.blanked &&
            (ramp_frames == 0u || regs.level != prev)) {
            recordAndPrepareWrite(gBridge, regs, &disp);
        }
    }
    if (status == LIUQIN_DISP_OK) {
        executeDispatch(disp);
#ifdef KERNEL
        publishServiceParametersIfPresent();
#endif
    }
    return status;
}

bool liuqin_display_bridge_tick_vsync(void)
{
    PendingDispatch disp{};
    bool changed = false;
    bool stillRamping = false;
    {
#ifdef KERNEL
        ScopedBridgeLock guard(bridgeLock());
#endif
        if (!gBridge->initialized) {
            return false;
        }
        LiuqinKtz8866Regs regs{};
        changed = liuqin_brightness_step_frame(&gBridge->brightness, &regs);
        stillRamping = liuqin_brightness_is_ramping(&gBridge->brightness);
        if (changed) {
            recordAndPrepareWrite(gBridge, regs, &disp);
        }
    }
    if (changed) {
        executeDispatch(disp);
#ifdef KERNEL
        publishServiceParametersIfPresent();
#endif
    }
    return changed || stillRamping;
}

LiuqinDisplayStatus liuqin_display_bridge_set_blank(bool blank,
                                                    uint16_t unblank_ramp_frames)
{
    PendingDispatch disp{};
    LiuqinDisplayStatus status = LIUQIN_DISP_OK;
    {
#ifdef KERNEL
        ScopedBridgeLock guard(bridgeLock());
#endif
        if (!gBridge->initialized) {
            return LIUQIN_DISP_ERR_STATE;
        }
        LiuqinKtz8866Regs regs{};
        status = liuqin_brightness_set_blank(&gBridge->brightness, blank, unblank_ramp_frames, &regs);
        if (status == LIUQIN_DISP_OK) {
            disp.hasBlank  = true;
            disp.blankVal  = blank;
            disp.blankHook = gBridge->hwBlankHook;
            disp.hookCtx   = gBridge->hwHookCtx;
            if (blank || unblank_ramp_frames == 0u) {
                recordAndPrepareWrite(gBridge, regs, &disp);
            }
        }
    }
    if (status == LIUQIN_DISP_OK) {
        executeDispatch(disp);
#ifdef KERNEL
        publishServiceParametersIfPresent();
#endif
    }
    return status;
}

LiuqinDisplayStatus liuqin_display_bridge_set_thermal_cap(uint16_t max_hw_level,
                                                          uint16_t ramp_frames)
{
    PendingDispatch disp{};
    LiuqinDisplayStatus status = LIUQIN_DISP_OK;
    {
#ifdef KERNEL
        ScopedBridgeLock guard(bridgeLock());
#endif
        if (!gBridge->initialized) {
            return LIUQIN_DISP_ERR_STATE;
        }
        const uint16_t prev = gBridge->brightness.current_hw;
        LiuqinKtz8866Regs regs{};
        status = liuqin_brightness_set_thermal_cap(&gBridge->brightness, max_hw_level, ramp_frames, &regs);
        if (status == LIUQIN_DISP_OK && !gBridge->brightness.blanked && regs.level != prev) {
            recordAndPrepareWrite(gBridge, regs, &disp);
        }
    }
    if (status == LIUQIN_DISP_OK) {
        executeDispatch(disp);
#ifdef KERNEL
        publishServiceParametersIfPresent();
#endif
    }
    return status;
}

LiuqinDisplayStatus liuqin_display_bridge_set_low_power(bool enabled,
                                                        uint16_t cap_hw_level,
                                                        uint16_t ramp_frames)
{
    PendingDispatch disp{};
    LiuqinDisplayStatus status = LIUQIN_DISP_OK;
    {
#ifdef KERNEL
        ScopedBridgeLock guard(bridgeLock());
#endif
        if (!gBridge->initialized) {
            return LIUQIN_DISP_ERR_STATE;
        }
        const uint16_t prev = gBridge->brightness.current_hw;
        LiuqinKtz8866Regs regs{};
        status = liuqin_brightness_set_low_power(&gBridge->brightness, enabled, cap_hw_level, ramp_frames, &regs);
        if (status == LIUQIN_DISP_OK && !gBridge->brightness.blanked && regs.level != prev) {
            recordAndPrepareWrite(gBridge, regs, &disp);
        }
    }
    if (status == LIUQIN_DISP_OK) {
        executeDispatch(disp);
#ifdef KERNEL
        publishServiceParametersIfPresent();
#endif
    }
    return status;
}

LiuqinDisplayStatus liuqin_display_bridge_select_hidpi_mode(uint32_t mode_index)
{
    const LiuqinHidpiMode *mode = liuqin_hidpi_get_mode(mode_index);
    if (!mode) {
        return LIUQIN_DISP_ERR_INVALID_ARG;
    }
    {
#ifdef KERNEL
        ScopedBridgeLock guard(bridgeLock());
#endif
        if (!gBridge->initialized) {
            return LIUQIN_DISP_ERR_STATE;
        }
        gBridge->hidpiModeIndex = mode->mode_id;
    }
#ifdef KERNEL
    publishServiceParametersIfPresent();
#endif
    return LIUQIN_DISP_OK;
}

LiuqinDisplayStatus liuqin_display_bridge_set_refresh_hz(uint32_t refresh_hz)
{
    const LiuqinRefreshProfile *prof = liuqin_display_get_refresh_profile(refresh_hz);
    if (!prof) {
        return LIUQIN_DISP_ERR_UNSUPPORTED;
    }
    {
#ifdef KERNEL
        ScopedBridgeLock guard(bridgeLock());
#endif
        if (!gBridge->initialized) {
            return LIUQIN_DISP_ERR_STATE;
        }
        gBridge->refreshHz = prof->refresh_hz;
        gBridge->timingId  = prof->timing_id;
    }
#ifdef KERNEL
    publishServiceParametersIfPresent();
#endif
    return LIUQIN_DISP_OK;
}

LiuqinDisplayStatus liuqin_display_bridge_get_status(LiuqinDisplayBridgeStatus *out_status)
{
    if (!out_status) {
        return LIUQIN_DISP_ERR_INVALID_ARG;
    }
#ifdef KERNEL
    ScopedBridgeLock guard(bridgeLock());
#endif
    if (!gBridge->initialized) {
        memset(out_status, 0, sizeof(*out_status));
        return LIUQIN_DISP_ERR_STATE;
    }
    fillStatusLocked(gBridge, out_status);
    return LIUQIN_DISP_OK;
}

#ifdef KERNEL
void liuqin_display_bridge_start_service(uint16_t initial_ktz_level)
{
    if (liuqin_display_bridge_init(initial_ktz_level, LIUQIN_REFRESH_DEFAULT_HZ) != LIUQIN_DISP_OK) {
        return;
    }
    if (__atomic_load_n(&gDisplayService, __ATOMIC_ACQUIRE) != nullptr) {
        return;
    }
    LiuqinDisplayBacklightService *svc = OSTypeAlloc(LiuqinDisplayBacklightService);
    if (!svc) {
        return;
    }
    if (!svc->init()) {
        svc->release();
        return;
    }
    svc->configureService();
    LiuqinDisplayBacklightService *expected = nullptr;
    if (!__atomic_compare_exchange_n(&gDisplayService, &expected, svc, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        svc->release();
        return;
    }
    svc->registerService();
    LiuqinDisplayBridgeStatus st{};
    (void)liuqin_display_bridge_get_status(&st);
    IOLog("LQ103 DISPLAY_BRIDGE ready ktz=%u hz=%u\n",
          static_cast<unsigned>(st.current_hw_level),
          static_cast<unsigned>(st.refresh_hz));
}
#endif // KERNEL

} // extern "C"
