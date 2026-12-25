// SPDX-License-Identifier: BSD-2-Clause-Patent
// Qualcomm SM8475 (Xiaomi Pad 6 Pro, liuqin) Phase 2 Power Manager driver shell.
//
// Coordinates:
//   - ADSP PAS1 (0x9fd00000 + 0x3100000) firmware ELF segment validation
//   - PMIC GLINK BATTMGR telemetry -> macOS IOPMPowerSource publishing
//   - SM8475 3-cluster CPU DVFS / thermal mitigation & 67W charge-control levels
//   - platform-sleep=1 suspend/resume sequencing, inhibit locks & wake arbitration
//
// Compiles cleanly under both arm64e-apple-ios27.0 (-mkernel -Werror) and
// freestanding C++17 host test harnesses (-Wall -Wextra -Werror).

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

extern "C" {
#include "LiuqinPmicGlink.h"
#include "LiuqinPowerPolicy.h"
}

#ifdef KERNEL
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#else
#include <errno.h>
#endif

#ifdef KERNEL

class LiuqinPowerSource : public IOPMPowerSource {
    OSDeclareDefaultStructors(LiuqinPowerSource)

    bool serialPublished = false;

    void setPropNumber(const char *key, int64_t value) {
        const OSSymbol *sym = OSSymbol::withCString(key);
        OSNumber *num = OSNumber::withNumber(static_cast<unsigned long long>(value), 32);
        if (sym && num) {
            setPSProperty(sym, num);
        }
        OSSafeReleaseNULL(num);
        OSSafeReleaseNULL(sym);
    }

    void setPropBool(const char *key, bool value) {
        const OSSymbol *sym = OSSymbol::withCString(key);
        if (sym) {
            setPSProperty(sym, value ? kOSBooleanTrue : kOSBooleanFalse);
        }
        OSSafeReleaseNULL(sym);
    }

    void setPropString(const char *key, const char *value) {
        const OSSymbol *sym = OSSymbol::withCString(key);
        OSString *str = OSString::withCString(value);
        if (sym && str) {
            setPSProperty(sym, str);
        }
        OSSafeReleaseNULL(str);
        OSSafeReleaseNULL(sym);
    }

    static void dictPutU32(OSDictionary *dict, const char *key, uint32_t value) {
        OSNumber *num = OSNumber::withNumber(static_cast<unsigned long long>(value), 32);
        if (num) {
            dict->setObject(key, num);
            num->release();
        }
    }

public:
    void free() override {
        IOPMPowerSource::free();
    }

    void publishSnapshot(const LiuqinPowerSourceSnapshot &snap) {
        setBatteryInstalled(snap.present);
        setExternalConnected(snap.external_connected);
        setExternalChargeCapable(snap.external_connected && !snap.charge_inhibited);
        setIsCharging(snap.is_charging);
        setAtWarnLevel(snap.at_warn_level);
        setAtCriticalLevel(snap.at_critical_level);
        setCurrentCapacity(snap.soc_pct);
        setMaxCapacity(100u);
        setVoltage(snap.voltage_mv);
        setAmperage(snap.current_ma);
        if (snap.cycle_count > 0u) {
            setCycleCount(snap.cycle_count);
        }

        const int timeRem = snap.is_charging
                                ? (snap.time_to_full_min >= 0 ? snap.time_to_full_min : 0xFFFF)
                                : (snap.time_to_empty_min >= 0 ? snap.time_to_empty_min : 0xFFFF);
        setTimeRemaining(timeRem);
        setAdapterInfo(snap.external_connected
                           ? static_cast<int>(snap.adapter_watts > 0u ? snap.adapter_watts : 1u)
                           : 0);

        if (!serialPublished) {
            if (const OSSymbol *ser = OSSymbol::withCString("LIUQIN-BAT-8600")) {
                setSerial(const_cast<OSSymbol *>(ser));
                ser->release();
                serialPublished = true;
            }
        }

        setPropBool("AppleRawExternalConnected", snap.external_connected);
        setPropBool("FullyCharged", snap.fully_charged);
        setPropBool("built-in", true);
        setPropString(kIOPMPSBatteryHealthKey, snap.health_good ? "Good" : "Check Battery");
        setPropNumber("PermanentFailureStatus", 0);
        setPropNumber("InstantAmperage", snap.current_ma);
        if (snap.temp_valid) {
            setPropNumber(kIOPMPSBatteryTemperatureKey, static_cast<int64_t>(snap.temp_deci_c) * 10);
        }
        if (snap.health_pct > 0u) {
            setPropNumber("MaximumCapacityPercent", snap.health_pct);
        }
        if (snap.remaining_capacity_mah > 0u) {
            setPropNumber("AppleRawCurrentCapacity", snap.remaining_capacity_mah);
        }
        if (snap.full_charge_capacity_mah > 0u) {
            setPropNumber("AppleRawMaxCapacity", snap.full_charge_capacity_mah);
            setPropNumber("NominalChargeCapacity", snap.full_charge_capacity_mah);
        }
        if (snap.design_capacity_mah > 0u) {
            setPropNumber(kIOPMPSDesignCapacityKey, snap.design_capacity_mah);
        }

        if (OSDictionary *bdata = OSDictionary::withCapacity(8)) {
            if (snap.design_capacity_mah > 0u) {
                dictPutU32(bdata, "DesignCapacity", snap.design_capacity_mah);
            }
            if (snap.full_charge_capacity_mah > 0u) {
                dictPutU32(bdata, "NominalChargeCapacity", snap.full_charge_capacity_mah);
                dictPutU32(bdata, "FullChargeCapacity", snap.full_charge_capacity_mah);
            }
            dictPutU32(bdata, "CycleCount", snap.cycle_count);
            dictPutU32(bdata, "PermanentFailureStatus", 0u);
            dictPutU32(bdata, "StateOfCharge", snap.soc_pct);
            if (const OSSymbol *key = OSSymbol::withCString("BatteryData")) {
                setPSProperty(key, bdata);
                key->release();
            }
            bdata->release();
        }

        if (OSDictionary *cdata = OSDictionary::withCapacity(4)) {
            const uint32_t notChgReason = (!snap.external_connected || snap.is_charging)
                                              ? 0u
                                              : (snap.charge_inhibited ? 0x400000u : 0x1u);
            dictPutU32(cdata, "IsCharging", snap.is_charging ? 1u : 0u);
            dictPutU32(cdata, "NotChargingReason", notChgReason);
            dictPutU32(cdata, "SlowChargingReason", 0u);
            if (const OSSymbol *key = OSSymbol::withCString("ChargerData")) {
                setPSProperty(key, cdata);
                key->release();
            }
            cdata->release();
        }

        if (OSDictionary *adapter = OSDictionary::withCapacity(5)) {
            dictPutU32(adapter, kIOPMPSAdapterDetailsFamilyKey, snap.adapter_family_code);
            if (snap.external_connected) {
                dictPutU32(adapter, kIOPMPSAdapterDetailsWattsKey, snap.adapter_watts);
                dictPutU32(adapter, kIOPMPSAdapterDetailsVoltage, snap.adapter_mv);
                dictPutU32(adapter, kIOPMPSAdapterDetailsAmperageKey, snap.adapter_ma);
            }
            if (const OSSymbol *key = OSSymbol::withCString(kIOPMPSAdapterDetailsKey)) {
                setPSProperty(key, adapter);
                key->release();
            }
            adapter->release();
        }

        updateStatus();
    }
};

OSDefineMetaClassAndStructors(LiuqinPowerSource, IOPMPowerSource)

#endif // KERNEL

namespace {

#ifdef KERNEL

IOLock *gPowerLock = nullptr;

IOLock *powerLock() {
    IOLock *l = __atomic_load_n(&gPowerLock, __ATOMIC_ACQUIRE);
    if (l) return l;
    IOLock *cand = IOLockAlloc();
    if (!cand) return nullptr;
    if (!__atomic_compare_exchange_n(&gPowerLock, &l, cand, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        IOLockFree(cand);
        return l;
    }
    return cand;
}

uint64_t kernelUptimeMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

#endif // KERNEL

struct LiuqinPowerController {
    bool initialized = false;
    bool adspValidated = false;
    LiuqinPowerMode powerMode = LIUQIN_POWER_MODE_AUTO;
    LiuqinPmicBatteryState pmic = {};
    LiuqinPowerSourceSnapshot snapshot = {};
    LiuqinDvfsState dvfs = {};
    LiuqinDvfsDecision lastDvfs = {};
    LiuqinSleepSequencer sleep = {};
    LiuqinAdspValidationResult lastAdsp = {};
#ifdef KERNEL
    LiuqinPowerSource *powerSource = nullptr;
#endif

    void reset(bool platformSleepEnabled, uint32_t chargeLimitPct) {
        liuqin_pmic_state_init(&pmic);
        (void)liuqin_pmic_set_charge_limit_cap(&pmic, chargeLimitPct);
        (void)liuqin_pmic_build_snapshot(&pmic, &snapshot);
        liuqin_dvfs_init(&dvfs);
        memset(&lastDvfs, 0, sizeof(lastDvfs));
        liuqin_sleep_init(&sleep, platformSleepEnabled);
        memset(&lastAdsp, 0, sizeof(lastAdsp));
        powerMode = LIUQIN_POWER_MODE_AUTO;
        adspValidated = false;
        initialized = true;
    }

    int feedGlink(const uint8_t *frame, size_t len, LiuqinPmicParsedEvent *evtOut) {
        if (!initialized) {
            reset(false, LIUQIN_CHARGE_LIMIT_OFF_PCT);
        }
        const int rc = liuqin_pmic_parse_message(&pmic, frame, len, evtOut);
        if (rc == LIUQIN_PMIC_OK) {
            (void)liuqin_pmic_build_snapshot(&pmic, &snapshot);
#ifdef KERNEL
            if (powerSource) {
                powerSource->publishSnapshot(snapshot);
            }
#endif
        }
        return rc;
    }

    int validateAdspImage(const uint8_t *elf, size_t len, uint64_t regionBase,
                          uint64_t regionSize, bool splitMdt,
                          LiuqinAdspValidationResult *resOut) {
        if (!initialized) {
            reset(false, LIUQIN_CHARGE_LIMIT_OFF_PCT);
        }
        const int rc = liuqin_adsp_validate_elf32(elf, len, regionBase, regionSize,
                                                  splitMdt, &lastAdsp);
        adspValidated = (rc == LIUQIN_ADSP_OK);
        if (resOut) {
            *resOut = lastAdsp;
        }
        return rc;
    }

    int updateThermal(int32_t socDeciC, int32_t skinDeciC, int32_t battDeciC,
                      uint64_t uptimeMs, LiuqinDvfsDecision *decOut) {
        if (!initialized) {
            reset(false, LIUQIN_CHARGE_LIMIT_OFF_PCT);
        }
        LiuqinDvfsInput in = {};
        in.soc_temp_deci_c = socDeciC;
        in.skin_temp_deci_c = skinDeciC;
        in.batt_temp_deci_c = (battDeciC != LIUQIN_TEMP_NONE)
                                  ? battDeciC
                                  : (snapshot.temp_valid ? snapshot.temp_deci_c : LIUQIN_TEMP_NONE);
        in.power_mode = powerMode;
        in.uptime_ms = uptimeMs;
        in.on_ac = snapshot.external_connected;
        in.battery_soc_known = snapshot.soc_known;
        in.battery_soc_pct = snapshot.soc_pct;
        liuqin_dvfs_evaluate(&dvfs, &in, &lastDvfs);
        if (decOut) {
            *decOut = lastDvfs;
        }
        return 0;
    }
};

LiuqinPowerController gCtrl = {};

#ifdef KERNEL
struct LockGuard {
    IOLock *lock;
    explicit LockGuard(IOLock *l) : lock(l) {
        if (lock) IOLockLock(lock);
    }
    ~LockGuard() {
        if (lock) IOLockUnlock(lock);
    }
};
#endif

} // namespace

extern "C" int liuqin_power_manager_start(bool platform_sleep_enabled, uint32_t charge_limit_pct) {
#ifdef KERNEL
    IOLock *lock = powerLock();
    if (!lock) return ENOMEM;
    LockGuard guard(lock);

    uint32_t bootSleep = 0u;
    if (PE_parse_boot_argn("platform-sleep", &bootSleep, sizeof(bootSleep)) && bootSleep == 1u) {
        platform_sleep_enabled = true;
    }
    uint32_t bootLimit = 0u;
    if (PE_parse_boot_argn("liuqin-charge-limit", &bootLimit, sizeof(bootLimit))) {
        charge_limit_pct = bootLimit;
    }
#endif
    if (charge_limit_pct != LIUQIN_CHARGE_LIMIT_OFF_PCT &&
        (charge_limit_pct < LIUQIN_CHARGE_LIMIT_MIN_PCT ||
         charge_limit_pct > LIUQIN_CHARGE_LIMIT_MAX_PCT)) {
        charge_limit_pct = LIUQIN_CHARGE_LIMIT_OFF_PCT;
    }

    gCtrl.reset(platform_sleep_enabled, charge_limit_pct);

#ifdef KERNEL
    if (!gCtrl.powerSource) {
        LiuqinPowerSource *ps = OSTypeAlloc(LiuqinPowerSource);
        if (ps && ps->init()) {
            gCtrl.powerSource = ps;
            ps->publishSnapshot(gCtrl.snapshot);
            ps->registerService();
        } else {
            OSSafeReleaseNULL(ps);
        }
    }
    printf("LQ103 POWER ready adsp=0x%llx+0x%llx platform-sleep=%u charge-limit=%u%%\n",
           static_cast<unsigned long long>(LIUQIN_ADSP_CARVEOUT_BASE),
           static_cast<unsigned long long>(LIUQIN_ADSP_CARVEOUT_SIZE),
           platform_sleep_enabled ? 1u : 0u,
           charge_limit_pct);
#endif
    return 0;
}

extern "C" int liuqin_power_manager_feed_glink(const uint8_t *frame, size_t len,
                                               LiuqinPmicParsedEvent *event_out) {
#ifdef KERNEL
    IOLock *lock = powerLock();
    if (!lock) return ENOMEM;
    LockGuard guard(lock);
#endif
    return gCtrl.feedGlink(frame, len, event_out);
}

extern "C" int liuqin_power_manager_validate_adsp(const uint8_t *elf, size_t len,
                                                  uint64_t region_base, uint64_t region_size,
                                                  bool split_mdt,
                                                  LiuqinAdspValidationResult *result_out) {
#ifdef KERNEL
    IOLock *lock = powerLock();
    if (!lock) return ENOMEM;
    LockGuard guard(lock);
#endif
    return gCtrl.validateAdspImage(elf, len, region_base, region_size, split_mdt, result_out);
}

extern "C" int liuqin_power_manager_update_thermal(int32_t soc_deci_c, int32_t skin_deci_c,
                                                   int32_t batt_deci_c, uint64_t uptime_ms,
                                                   LiuqinDvfsDecision *decision_out) {
#ifdef KERNEL
    IOLock *lock = powerLock();
    if (!lock) return ENOMEM;
    LockGuard guard(lock);
    if (uptime_ms == 0ULL) {
        uptime_ms = kernelUptimeMs();
    }
#endif
    return gCtrl.updateThermal(soc_deci_c, skin_deci_c, batt_deci_c, uptime_ms, decision_out);
}

extern "C" int liuqin_power_manager_set_mode(uint32_t mode) {
    if (mode > static_cast<uint32_t>(LIUQIN_POWER_MODE_HIGH_POWER)) {
        return EINVAL;
    }
#ifdef KERNEL
    IOLock *lock = powerLock();
    if (!lock) return ENOMEM;
    LockGuard guard(lock);
#endif
    if (!gCtrl.initialized) {
        gCtrl.reset(false, LIUQIN_CHARGE_LIMIT_OFF_PCT);
    }
    gCtrl.powerMode = static_cast<LiuqinPowerMode>(mode);
    return 0;
}

extern "C" int liuqin_power_manager_set_charge_limit(uint32_t limit_pct) {
#ifdef KERNEL
    IOLock *lock = powerLock();
    if (!lock) return ENOMEM;
    LockGuard guard(lock);
#endif
    if (!gCtrl.initialized) {
        gCtrl.reset(false, LIUQIN_CHARGE_LIMIT_OFF_PCT);
    }
    const int rc = liuqin_pmic_set_charge_limit_cap(&gCtrl.pmic, limit_pct);
    if (rc == LIUQIN_PMIC_OK) {
        (void)liuqin_pmic_build_snapshot(&gCtrl.pmic, &gCtrl.snapshot);
#ifdef KERNEL
        if (gCtrl.powerSource) {
            gCtrl.powerSource->publishSnapshot(gCtrl.snapshot);
        }
#endif
    }
    return rc;
}

extern "C" void liuqin_power_manager_inhibit_acquire(uint32_t inhibit_mask) {
#ifdef KERNEL
    IOLock *lock = powerLock();
    if (!lock) return;
    LockGuard guard(lock);
#endif
    if (!gCtrl.initialized) {
        gCtrl.reset(false, LIUQIN_CHARGE_LIMIT_OFF_PCT);
    }
    liuqin_sleep_inhibit_acquire(&gCtrl.sleep, inhibit_mask);
}

extern "C" void liuqin_power_manager_inhibit_release(uint32_t inhibit_mask) {
#ifdef KERNEL
    IOLock *lock = powerLock();
    if (!lock) return;
    LockGuard guard(lock);
#endif
    if (!gCtrl.initialized) {
        return;
    }
    liuqin_sleep_inhibit_release(&gCtrl.sleep, inhibit_mask);
}

extern "C" void liuqin_power_manager_set_wake_sources(uint32_t wake_mask) {
#ifdef KERNEL
    IOLock *lock = powerLock();
    if (!lock) return;
    LockGuard guard(lock);
#endif
    if (!gCtrl.initialized) {
        gCtrl.reset(false, LIUQIN_CHARGE_LIMIT_OFF_PCT);
    }
    liuqin_sleep_set_wake_sources(&gCtrl.sleep, wake_mask);
}

extern "C" int liuqin_power_manager_prepare_sleep(bool deep_system_suspend, bool lid_closed,
                                                  uint32_t secondary_online_mask,
                                                  uint64_t resume_entry_paddr,
                                                  uint32_t *out_psci_fn,
                                                  uint32_t *out_psci_power_state) {
#ifdef KERNEL
    IOLock *lock = powerLock();
    if (!lock) return LIUQIN_SLEEP_REJECT_NULL;
    LockGuard guard(lock);
#endif
    if (!gCtrl.initialized) {
        gCtrl.reset(false, LIUQIN_CHARGE_LIMIT_OFF_PCT);
    }
    return static_cast<int>(liuqin_sleep_begin(&gCtrl.sleep, deep_system_suspend, lid_closed,
                                               secondary_online_mask, resume_entry_paddr,
                                               out_psci_fn, out_psci_power_state));
}

extern "C" bool liuqin_power_manager_handle_wake(uint32_t raw_wake_mask,
                                                 uint32_t *out_primary_wake) {
#ifdef KERNEL
    IOLock *lock = powerLock();
    if (!lock) return false;
    LockGuard guard(lock);
#endif
    if (!gCtrl.initialized) {
        return false;
    }
    return liuqin_sleep_handle_wake(&gCtrl.sleep, raw_wake_mask, out_primary_wake);
}

extern "C" int liuqin_power_manager_snapshot(LiuqinPowerSourceSnapshot *out) {
    if (!out) {
        return EINVAL;
    }
#ifdef KERNEL
    IOLock *lock = powerLock();
    if (!lock) return ENOMEM;
    LockGuard guard(lock);
#endif
    if (!gCtrl.initialized) {
        gCtrl.reset(false, LIUQIN_CHARGE_LIMIT_OFF_PCT);
    }
    *out = gCtrl.snapshot;
    return 0;
}

extern "C" int liuqin_power_manager_last_dvfs(LiuqinDvfsDecision *out) {
    if (!out) {
        return EINVAL;
    }
#ifdef KERNEL
    IOLock *lock = powerLock();
    if (!lock) return ENOMEM;
    LockGuard guard(lock);
#endif
    if (!gCtrl.initialized) {
        gCtrl.reset(false, LIUQIN_CHARGE_LIMIT_OFF_PCT);
    }
    *out = gCtrl.lastDvfs;
    return 0;
}
