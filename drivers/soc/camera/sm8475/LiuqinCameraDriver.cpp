// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi Pad 6 Pro (liuqin, Qualcomm SM8475 / cape) Phase 5 Dual Camera Driver
// (Rear Samsung S5KJN1 50MP + Front Sony IMX596 20MP) — XNU IOKit IOService
// (`liuqin-camera`) and host-testable C++17 controller shell.
//
// Publishes CoreMediaIO-ready capabilities and C ABI (`liuqin_camera_*`):
//   - Rear Samsung S5KJN1 (0x38E1 @ 0x0000, CCI0 M1 @ 0x10, CSIPHY3 4-lane,
//     MCLK2 gpio102 19.2 MHz, RST gpio126, AVDD gpio52, DVDD gpio85, pm8350c_l1)
//     -> DT-verified against yzddmr6/linux-sm8450-liuqin sm8475-xiaomi-liuqin.dts.
//   - Front Sony IMX596 (0x0596 @ 0x0016, landscape FaceTime/Zoom 2592x1944 /
//     1920x1080 / 1280x720) -> board GPIOs/regulators gated AWAITING_DT_DUMP
//     until on-device camera DT override is applied.
//   - Strict fail-closed hardware privacy interlock on stream stop, last-client
//     close, service stop/free, and userspace `"privacy-shutdown"` property write.
//
// Keeps static writable __DATA minimal (runtime state heap-allocated via
// IOMallocData under #ifdef KERNEL) and uses ONLY standard XNU Kernel.framework
// headers so it compiles cleanly under arm64e-apple-ios27.0 (-mkernel -Werror)
// as well as Linux C++17 host test harnesses.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

extern "C" {
#include "LiuqinCameraCamss.h"
}

#ifdef KERNEL
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#else
#include <errno.h>
#endif

namespace {

#ifdef KERNEL

constexpr char kServiceName[]            = "liuqin-camera";
constexpr char kCompatibleString[]       = "xiaomi,liuqin-sm8475-camss";
constexpr char kRearSensorLabel[]        = "Samsung S5KJN1 (50MP)";
constexpr char kFrontSensorLabel[]       = "Sony IMX596 (20MP)";
constexpr char kOrientationLandscape[]   = "landscape";
constexpr char kPixFmtRaw10[]            = "RAW10";
constexpr char kPixFmtNv12[]             = "NV12";

struct KernelMmioRegion {
    IOMemoryMap *map;
    uintptr_t    va;

    bool mapRange(uint64_t phys, size_t bytes)
    {
        if (va != 0u) {
            return true;
        }
        IODeviceMemory *mem = IODeviceMemory::withRange(phys, bytes);
        map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(mem);
        va = map ? static_cast<uintptr_t>(map->getVirtualAddress()) : 0u;
        return va != 0u;
    }

    void unmap()
    {
        OSSafeReleaseNULL(map);
        va = 0u;
    }
};

uint32_t kernelMmioRead32(void *ctx, uint32_t off)
{
    const uintptr_t base = reinterpret_cast<uintptr_t>(ctx);
    return *reinterpret_cast<volatile uint32_t *>(base + off);
}

void kernelMmioWrite32(void *ctx, uint32_t off, uint32_t val)
{
    const uintptr_t base = reinterpret_cast<uintptr_t>(ctx);
    *reinterpret_cast<volatile uint32_t *>(base + off) = val;
#if defined(__aarch64__)
    __asm__ volatile("dsb sy" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

void kernelDelayUs(void *, uint32_t us)
{
    if (us > 0u) {
        IODelay(us);
    }
}

uint64_t kernelReadQtimer(void *)
{
#if defined(__aarch64__)
    uint64_t cnt = 0ULL;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(cnt));
    return cnt;
#else
    return 0ULL;
#endif
}

#endif // KERNEL

struct CameraDriverState {
    bool                initialized;
    bool                hwMmioActive;
    LiuqinCciController cci[LIUQIN_CCI_NUM_CONTROLLERS];
    LiuqinCamPipeline   pipes[LIUQIN_CAM_SLOT_COUNT];
#ifdef KERNEL
    KernelMmioRegion    cciMmio[LIUQIN_CCI_NUM_CONTROLLERS];
    KernelMmioRegion    csiphyRearMmio;
    KernelMmioRegion    csiphyFrontMmio;
    KernelMmioRegion    csidWrapperMmio;
    KernelMmioRegion    csid0Mmio;
    KernelMmioRegion    vfe0Mmio;
#endif
};

static bool validSlot(LiuqinCamSensorSlot slot)
{
    return slot == LIUQIN_CAM_SLOT_REAR_S5KJN1 || slot == LIUQIN_CAM_SLOT_FRONT_IMX596;
}

static void privacyShutdownAllLocked(CameraDriverState *st)
{
    if (!st || !st->initialized) {
        return;
    }
    for (uint32_t i = 0u; i < static_cast<uint32_t>(LIUQIN_CAM_SLOT_COUNT); i++) {
        if (st->pipes[i].initialized) {
            st->pipes[i].active_clients = 0u;
            (void)liuqin_cam_emergency_privacy_shutdown(&st->pipes[i]);
        }
    }
}

#ifdef KERNEL

/* Minimal static __DATA footprint: three pointers only (state lives in IOMallocData). */
IOLock            *gCameraLock  = nullptr;
CameraDriverState *gCameraState = nullptr;

IOLock *cameraLock()
{
    IOLock *l = __atomic_load_n(&gCameraLock, __ATOMIC_ACQUIRE);
    if (l) {
        return l;
    }
    IOLock *cand = IOLockAlloc();
    if (!cand) {
        return nullptr;
    }
    if (!__atomic_compare_exchange_n(&gCameraLock, &l, cand, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        IOLockFree(cand);
        return l;
    }
    return cand;
}

class ScopedCameraLock {
    IOLock *lock_;
public:
    explicit ScopedCameraLock(IOLock *l) : lock_(l)
    {
        if (lock_) {
            IOLockLock(lock_);
        }
    }
    ~ScopedCameraLock()
    {
        if (lock_) {
            IOLockUnlock(lock_);
        }
    }
};

CameraDriverState *ensureStateLocked()
{
    if (!gCameraState) {
        void *mem = IOMallocData(sizeof(CameraDriverState));
        if (!mem) {
            return nullptr;
        }
        memset(mem, 0, sizeof(CameraDriverState));
        gCameraState = static_cast<CameraDriverState *>(mem);
    }
    return gCameraState;
}

void unmapRegionsLocked(CameraDriverState *st)
{
    if (!st) {
        return;
    }
    st->vfe0Mmio.unmap();
    st->csid0Mmio.unmap();
    st->csidWrapperMmio.unmap();
    st->csiphyFrontMmio.unmap();
    st->csiphyRearMmio.unmap();
    st->cciMmio[1].unmap();
    st->cciMmio[0].unmap();
    st->hwMmioActive = false;
}

void releaseStateLocked()
{
    if (gCameraState) {
        privacyShutdownAllLocked(gCameraState);
        unmapRegionsLocked(gCameraState);
        IOFreeData(gCameraState, sizeof(CameraDriverState));
        gCameraState = nullptr;
    }
}

#else // !KERNEL

CameraDriverState  gHostCameraStorage{};
CameraDriverState *gCameraState = &gHostCameraStorage;

CameraDriverState *ensureStateLocked()
{
    return gCameraState;
}

void releaseStateLocked()
{
    if (gCameraState) {
        privacyShutdownAllLocked(gCameraState);
        memset(gCameraState, 0, sizeof(*gCameraState));
    }
}

#endif // KERNEL

} // namespace

#ifdef KERNEL

// File-scope IOService subclass required by XNU OSDeclareDefaultStructors / PAC metaclass ABI.
class LiuqinCameraService : public IOService {
    OSDeclareDefaultStructors(LiuqinCameraService)

    void setU32Prop(const char *key, uint32_t value)
    {
        setProperty(key, static_cast<unsigned long long>(value), 32u);
    }

    void setU64Prop(const char *key, uint64_t value)
    {
        setProperty(key, static_cast<unsigned long long>(value), 64u);
    }

public:
    bool configureHardwareLocked(CameraDriverState *st, bool enableColdMmio)
    {
        if (!st) {
            return false;
        }

        LiuqinCamMmioOps cci0Ops{};
        LiuqinCamMmioOps cci1Ops{};
        LiuqinCamMmioOps csiphyRearOps{};
        LiuqinCamMmioOps csiphyFrontOps{};
        LiuqinCamMmioOps csidWrapOps{};
        LiuqinCamMmioOps csid0Ops{};
        LiuqinCamMmioOps vfe0Ops{};
        LiuqinCamPlatformOps platOps{};
        platOps.read_qtimer = kernelReadQtimer;

        bool mappedOk = false;
        if (enableColdMmio) {
            const bool okCci0   = st->cciMmio[0].mapRange(LIUQIN_CAM_CCI0_BASE, LIUQIN_CAM_CCI0_SIZE);
            const bool okCci1   = st->cciMmio[1].mapRange(LIUQIN_CAM_CCI1_BASE, LIUQIN_CAM_CCI1_SIZE);
            const bool okPhyR   = st->csiphyRearMmio.mapRange(LIUQIN_CAM_CSIPHY3_BASE, LIUQIN_CAM_CSIPHY_SIZE);
            const bool okPhyF   = st->csiphyFrontMmio.mapRange(LIUQIN_CAM_CSIPHY2_BASE, LIUQIN_CAM_CSIPHY_SIZE);
            const bool okWrap   = st->csidWrapperMmio.mapRange(LIUQIN_CAM_CSID_WRAPPER_BASE, LIUQIN_CAM_CSID_WRAPPER_SIZE);
            const bool okCsid0  = st->csid0Mmio.mapRange(LIUQIN_CAM_CSID0_BASE, LIUQIN_CAM_CSID0_SIZE);
            const bool okVfe0   = st->vfe0Mmio.mapRange(LIUQIN_CAM_VFE0_BASE, LIUQIN_CAM_VFE0_SIZE);

            if (okCci0) {
                cci0Ops = { kernelMmioRead32, kernelMmioWrite32, kernelDelayUs,
                            reinterpret_cast<void *>(st->cciMmio[0].va) };
                (void)liuqin_cci_init(&st->cci[0], 0u,
                                      LIUQIN_CCI_SPEED_FAST_PLUS_1M,
                                      LIUQIN_CCI_SPEED_FAST_PLUS_1M,
                                      &cci0Ops);
            }
            if (okCci1) {
                cci1Ops = { kernelMmioRead32, kernelMmioWrite32, kernelDelayUs,
                            reinterpret_cast<void *>(st->cciMmio[1].va) };
                (void)liuqin_cci_init(&st->cci[1], 1u,
                                      LIUQIN_CCI_SPEED_FAST_PLUS_1M,
                                      LIUQIN_CCI_SPEED_FAST_PLUS_1M,
                                      &cci1Ops);
            }
            if (okPhyR) {
                csiphyRearOps = { kernelMmioRead32, kernelMmioWrite32, kernelDelayUs,
                                  reinterpret_cast<void *>(st->csiphyRearMmio.va) };
            }
            if (okPhyF) {
                csiphyFrontOps = { kernelMmioRead32, kernelMmioWrite32, kernelDelayUs,
                                   reinterpret_cast<void *>(st->csiphyFrontMmio.va) };
            }
            if (okWrap) {
                csidWrapOps = { kernelMmioRead32, kernelMmioWrite32, kernelDelayUs,
                                reinterpret_cast<void *>(st->csidWrapperMmio.va) };
            }
            if (okCsid0) {
                csid0Ops = { kernelMmioRead32, kernelMmioWrite32, kernelDelayUs,
                             reinterpret_cast<void *>(st->csid0Mmio.va) };
            }
            if (okVfe0) {
                vfe0Ops = { kernelMmioRead32, kernelMmioWrite32, kernelDelayUs,
                            reinterpret_cast<void *>(st->vfe0Mmio.va) };
            }
            mappedOk = okCci0 && okPhyR && okWrap && okCsid0 && okVfe0;
        }
        st->hwMmioActive = mappedOk;

        const int rcRear = liuqin_cam_pipeline_init(
            &st->pipes[LIUQIN_CAM_SLOT_REAR_S5KJN1],
            LIUQIN_CAM_SLOT_REAR_S5KJN1,
            &st->cci[LIUQIN_REAR_S5KJN1_CCI_INDEX],
            mappedOk ? &csiphyRearOps : nullptr,
            mappedOk ? &csidWrapOps : nullptr,
            mappedOk ? &csid0Ops : nullptr,
            mappedOk ? &vfe0Ops : nullptr,
            &platOps);

        const int rcFront = liuqin_cam_pipeline_init(
            &st->pipes[LIUQIN_CAM_SLOT_FRONT_IMX596],
            LIUQIN_CAM_SLOT_FRONT_IMX596,
            &st->cci[LIUQIN_FRONT_IMX596_CCI_INDEX_PLACEHOLDER],
            mappedOk ? &csiphyFrontOps : nullptr,
            mappedOk ? &csidWrapOps : nullptr,
            mappedOk ? &csid0Ops : nullptr,
            mappedOk ? &vfe0Ops : nullptr,
            &platOps);

        st->initialized = (rcRear == LIUQIN_CAM_OK && rcFront == LIUQIN_CAM_OK);

        setName(kServiceName);
        setProperty("compatible", kCompatibleString);
        setProperty("CoreMediaIO-Ready", kOSBooleanTrue);
        setProperty("RearSensorName", kRearSensorLabel);
        setProperty("FrontSensorName", kFrontSensorLabel);
        setProperty("FrontOrientation", kOrientationLandscape);
        setProperty("PixelFormatPrimary", kPixFmtRaw10);
        setProperty("PixelFormatSecondary", kPixFmtNv12);

        setU64Prop("camcc-base", LIUQIN_CAM_CAMCC_BASE);
        setU64Prop("cci0-base", LIUQIN_CAM_CCI0_BASE);
        setU64Prop("cci1-base", LIUQIN_CAM_CCI1_BASE);
        setU64Prop("vfe0-base", LIUQIN_CAM_VFE0_BASE);
        setU64Prop("csid-wrapper-base", LIUQIN_CAM_CSID_WRAPPER_BASE);
        setU64Prop("csid0-base", LIUQIN_CAM_CSID0_BASE);
        setU64Prop("csiphy3-base", LIUQIN_CAM_CSIPHY3_BASE);
        setU32Prop("apps-smmu-sid", LIUQIN_CAM_APPS_SMMU_SID);
        setU32Prop("RearChipIdExpected", LIUQIN_S5KJN1_CHIP_ID);
        setU32Prop("FrontChipIdExpected", LIUQIN_IMX596_CHIP_ID);
        setU32Prop("RearRotationDeg", LIUQIN_REAR_S5KJN1_ROTATION_DEG);
        setU32Prop("FrontRotationDeg", LIUQIN_FRONT_IMX596_ROTATION_DEG);
        setProperty("MmioActive", st->hwMmioActive ? kOSBooleanTrue : kOSBooleanFalse);

        publishTelemetryLocked(st);
        return st->initialized;
    }

    void publishTelemetryLocked(const CameraDriverState *st)
    {
        if (!st || !st->initialized) {
            return;
        }
        LiuqinCamSnapshot rear{};
        LiuqinCamSnapshot front{};
        liuqin_cam_snapshot(&st->pipes[LIUQIN_CAM_SLOT_REAR_S5KJN1], &rear);
        liuqin_cam_snapshot(&st->pipes[LIUQIN_CAM_SLOT_FRONT_IMX596], &front);

        setProperty("RearBoardDtVerified", rear.dt_verified ? kOSBooleanTrue : kOSBooleanFalse);
        setProperty("FrontBoardDtVerified", front.dt_verified ? kOSBooleanTrue : kOSBooleanFalse);
        setProperty("FrontAwaitingDtDump", front.dt_verified ? kOSBooleanFalse : kOSBooleanTrue);
        setProperty("RearProbed", rear.probed ? kOSBooleanTrue : kOSBooleanFalse);
        setProperty("FrontProbed", front.probed ? kOSBooleanTrue : kOSBooleanFalse);
        setProperty("RearStreaming", rear.streaming ? kOSBooleanTrue : kOSBooleanFalse);
        setProperty("FrontStreaming", front.streaming ? kOSBooleanTrue : kOSBooleanFalse);
        setProperty("PrivacyQuiesced",
                    (rear.privacy_quiesced && front.privacy_quiesced) ? kOSBooleanTrue : kOSBooleanFalse);

        setU32Prop("RearActiveWidth", rear.width);
        setU32Prop("RearActiveHeight", rear.height);
        setU32Prop("FrontActiveWidth", front.width);
        setU32Prop("FrontActiveHeight", front.height);
        setU32Prop("ActiveClients", rear.active_clients + front.active_clients);
        setU64Prop("RearFramesCaptured", rear.frames_captured);
        setU64Prop("FrontFramesCaptured", front.frames_captured);
        setU32Prop("PrivacyShutdownCount", rear.privacy_shutdowns + front.privacy_shutdowns);
    }

    IOReturn setProperties(OSObject *properties) override
    {
        OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
        if (!dict) {
            return kIOReturnBadArgument;
        }
        IOLock *lock = cameraLock();
        if (!lock) {
            return kIOReturnNotReady;
        }
        ScopedCameraLock guard(lock);
        if (!gCameraState || !gCameraState->initialized) {
            return kIOReturnNotReady;
        }

        if (OSBoolean *killSw = OSDynamicCast(OSBoolean, dict->getObject("privacy-shutdown"))) {
            if (killSw->getValue()) {
                privacyShutdownAllLocked(gCameraState);
                publishTelemetryLocked(gCameraState);
                return kIOReturnSuccess;
            }
        }
        return kIOReturnUnsupported;
    }

    void stop(IOService *provider) override
    {
        IOLock *lock = cameraLock();
        if (lock) {
            ScopedCameraLock guard(lock);
            privacyShutdownAllLocked(gCameraState);
            publishTelemetryLocked(gCameraState);
        }
        IOService::stop(provider);
    }

    void free() override
    {
        IOLock *lock = cameraLock();
        if (lock) {
            ScopedCameraLock guard(lock);
            privacyShutdownAllLocked(gCameraState);
        }
        IOService::free();
    }
};

OSDefineMetaClassAndStructors(LiuqinCameraService, IOService)

namespace {
LiuqinCameraService *gCameraService = nullptr;
} // namespace

static void syncTelemetryLocked(const CameraDriverState *st)
{
    if (gCameraService && st) {
        gCameraService->publishTelemetryLocked(st);
    }
}

#endif // KERNEL

/* =========================================================================
 * Shared C ABI (`liuqin_camera_*`) for Kernel & Host C++17 Consumers
 * ========================================================================= */

#ifdef KERNEL

extern "C" int liuqin_camera_start(void)
{
    IOLock *lock = cameraLock();
    if (!lock) {
        return ENOMEM;
    }
    ScopedCameraLock guard(lock);

    CameraDriverState *st = ensureStateLocked();
    if (!st) {
        return ENOMEM;
    }

    if (gCameraService != nullptr) {
        gCameraService->publishTelemetryLocked(st);
        return 0;
    }

    uint32_t enableColdMmio = 0u;
    (void)PE_parse_boot_argn("liuqin-camera", &enableColdMmio, sizeof(enableColdMmio));

    LiuqinCameraService *svc = OSTypeAlloc(LiuqinCameraService);
    if (!svc || !svc->init()) {
        OSSafeReleaseNULL(svc);
        return ENOMEM;
    }
    (void)svc->configureHardwareLocked(st, enableColdMmio != 0u);

    if (IOService *platform = IOService::getPlatform()) {
        if (svc->attach(platform)) {
            svc->registerService();
        }
    }
    gCameraService = svc;

    IOLog("LQ103 CAMERA ready cci0=0x%x cci1=0x%x vfe0=0x%x csid0=0x%x csiphy3=0x%x rear=S5KJN1(0x%04x) front=IMX596(0x%04x,dt_gated) mmio=%u\n",
          static_cast<unsigned>(LIUQIN_CAM_CCI0_BASE),
          static_cast<unsigned>(LIUQIN_CAM_CCI1_BASE),
          static_cast<unsigned>(LIUQIN_CAM_VFE0_BASE),
          static_cast<unsigned>(LIUQIN_CAM_CSID0_BASE),
          static_cast<unsigned>(LIUQIN_CAM_CSIPHY3_BASE),
          static_cast<unsigned>(LIUQIN_S5KJN1_CHIP_ID),
          static_cast<unsigned>(LIUQIN_IMX596_CHIP_ID),
          enableColdMmio != 0u ? 1u : 0u);
    return 0;
}

extern "C" int liuqin_camera_shutdown(void)
{
    IOLock *lock = cameraLock();
    if (!lock) {
        return LIUQIN_CAM_ERR_UNINIT;
    }
    LiuqinCameraService *svcToRelease = nullptr;
    {
        ScopedCameraLock guard(lock);
        privacyShutdownAllLocked(gCameraState);
        if (gCameraService) {
            gCameraService->publishTelemetryLocked(gCameraState);
            svcToRelease = gCameraService;
            gCameraService = nullptr;
        }
        releaseStateLocked();
    }
    /* Release outside non-recursive IOLock so free() cannot self-deadlock. */
    OSSafeReleaseNULL(svcToRelease);
    return LIUQIN_CAM_OK;
}

#else // !KERNEL: host-testable C++17 driver shell

extern "C" int liuqin_camera_host_init(const LiuqinCamMmioOps *cci0_mmio,
                                       const LiuqinCamMmioOps *cci1_mmio,
                                       const LiuqinCamMmioOps *csiphy_rear_mmio,
                                       const LiuqinCamMmioOps *csiphy_front_mmio,
                                       const LiuqinCamMmioOps *csid_wrapper_mmio,
                                       const LiuqinCamMmioOps *csid_mmio,
                                       const LiuqinCamMmioOps *vfe_mmio,
                                       const LiuqinCamPlatformOps *plat)
{
    CameraDriverState *st = ensureStateLocked();
    memset(st, 0, sizeof(*st));

    if (cci0_mmio) {
        int rc = liuqin_cci_init(&st->cci[0], 0u,
                                 LIUQIN_CCI_SPEED_FAST_PLUS_1M,
                                 LIUQIN_CCI_SPEED_FAST_PLUS_1M,
                                 cci0_mmio);
        if (rc != LIUQIN_CAM_OK) {
            return rc;
        }
    }
    if (cci1_mmio) {
        int rc = liuqin_cci_init(&st->cci[1], 1u,
                                 LIUQIN_CCI_SPEED_FAST_PLUS_1M,
                                 LIUQIN_CCI_SPEED_FAST_PLUS_1M,
                                 cci1_mmio);
        if (rc != LIUQIN_CAM_OK) {
            return rc;
        }
    }

    int rc = liuqin_cam_pipeline_init(
        &st->pipes[LIUQIN_CAM_SLOT_REAR_S5KJN1],
        LIUQIN_CAM_SLOT_REAR_S5KJN1,
        &st->cci[LIUQIN_REAR_S5KJN1_CCI_INDEX],
        csiphy_rear_mmio,
        csid_wrapper_mmio,
        csid_mmio,
        vfe_mmio,
        plat);
    if (rc != LIUQIN_CAM_OK) {
        return rc;
    }

    rc = liuqin_cam_pipeline_init(
        &st->pipes[LIUQIN_CAM_SLOT_FRONT_IMX596],
        LIUQIN_CAM_SLOT_FRONT_IMX596,
        &st->cci[LIUQIN_FRONT_IMX596_CCI_INDEX_PLACEHOLDER],
        csiphy_front_mmio,
        csid_wrapper_mmio,
        csid_mmio,
        vfe_mmio,
        plat);
    if (rc != LIUQIN_CAM_OK) {
        return rc;
    }

    st->hwMmioActive = (cci0_mmio != nullptr || cci1_mmio != nullptr);
    st->initialized  = true;
    return LIUQIN_CAM_OK;
}

extern "C" int liuqin_camera_start(void)
{
    return liuqin_camera_host_init(nullptr, nullptr, nullptr, nullptr,
                                   nullptr, nullptr, nullptr, nullptr);
}

extern "C" int liuqin_camera_shutdown(void)
{
    releaseStateLocked();
    return LIUQIN_CAM_OK;
}

#endif // KERNEL

#ifdef KERNEL
#define CAM_LOCK_OR_RETURN(err_rc)            \
    IOLock *cam_lock_ = cameraLock();         \
    if (!cam_lock_) {                         \
        return (err_rc);                      \
    }                                         \
    ScopedCameraLock cam_guard_(cam_lock_);   \
    CameraDriverState *st = gCameraState;     \
    if (!st || !st->initialized) {            \
        return LIUQIN_CAM_ERR_UNINIT;         \
    }
#define CAM_SYNC_TELEMETRY(st_ptr) syncTelemetryLocked(st_ptr)
#else
#define CAM_LOCK_OR_RETURN(err_rc)            \
    (void)(err_rc);                           \
    CameraDriverState *st = gCameraState;     \
    if (!st || !st->initialized) {            \
        return LIUQIN_CAM_ERR_UNINIT;         \
    }
#define CAM_SYNC_TELEMETRY(st_ptr) do { (void)(st_ptr); } while (0)
#endif

extern "C" int liuqin_camera_apply_board_override(LiuqinCamSensorSlot slot,
                                                  const LiuqinCamBoardConfig *cfg)
{
    if (!validSlot(slot) || !cfg) {
        return cfg ? LIUQIN_CAM_ERR_INVAL : LIUQIN_CAM_ERR_NULL;
    }
    CAM_LOCK_OR_RETURN(LIUQIN_CAM_ERR_UNINIT)
    const int rc = liuqin_cam_apply_board_override(&st->pipes[slot], cfg);
    if (rc == LIUQIN_CAM_OK) {
        st->pipes[slot].cci = &st->cci[cfg->cci_index];
        CAM_SYNC_TELEMETRY(st);
    }
    return rc;
}

extern "C" int liuqin_camera_get_capabilities(LiuqinCamSensorSlot slot,
                                              LiuqinCamCapabilities *out)
{
    if (!out) {
        return LIUQIN_CAM_ERR_NULL;
    }
    if (!validSlot(slot)) {
        return LIUQIN_CAM_ERR_INVAL;
    }
#ifdef KERNEL
    IOLock *lock = cameraLock();
    if (!lock) {
        return liuqin_cam_get_capabilities(slot, nullptr, out);
    }
    ScopedCameraLock guard(lock);
#endif
    const LiuqinCamBoardConfig *ovr =
        (gCameraState && gCameraState->initialized) ? &gCameraState->pipes[slot].board : nullptr;
    return liuqin_cam_get_capabilities(slot, ovr, out);
}

extern "C" int liuqin_camera_probe_sensor(LiuqinCamSensorSlot slot, uint16_t *out_chip_id)
{
    if (!validSlot(slot)) {
        return LIUQIN_CAM_ERR_INVAL;
    }
    CAM_LOCK_OR_RETURN(LIUQIN_CAM_ERR_UNINIT)
    const int rc = liuqin_cam_probe_sensor(&st->pipes[slot], out_chip_id);
    CAM_SYNC_TELEMETRY(st);
    return rc;
}

extern "C" int liuqin_camera_open(LiuqinCamSensorSlot slot)
{
    if (!validSlot(slot)) {
        return LIUQIN_CAM_ERR_INVAL;
    }
    CAM_LOCK_OR_RETURN(LIUQIN_CAM_ERR_UNINIT)
    const int rc = liuqin_cam_client_open(&st->pipes[slot]);
    CAM_SYNC_TELEMETRY(st);
    return rc;
}

extern "C" int liuqin_camera_close(LiuqinCamSensorSlot slot)
{
    if (!validSlot(slot)) {
        return LIUQIN_CAM_ERR_INVAL;
    }
    CAM_LOCK_OR_RETURN(LIUQIN_CAM_ERR_UNINIT)
    const int rc = liuqin_cam_client_close(&st->pipes[slot]);
    CAM_SYNC_TELEMETRY(st);
    return rc;
}

extern "C" int liuqin_camera_set_mode(LiuqinCamSensorSlot slot,
                                      uint8_t mode_index,
                                      LiuqinCamPixelFormat pixfmt)
{
    if (!validSlot(slot)) {
        return LIUQIN_CAM_ERR_INVAL;
    }
    CAM_LOCK_OR_RETURN(LIUQIN_CAM_ERR_UNINIT)
    const int rc = liuqin_cam_set_mode(&st->pipes[slot], mode_index, pixfmt);
    if (rc == LIUQIN_CAM_OK) {
        CAM_SYNC_TELEMETRY(st);
    }
    return rc;
}

extern "C" int liuqin_camera_set_orientation(LiuqinCamSensorSlot slot,
                                             bool hmirror,
                                             bool vflip)
{
    if (!validSlot(slot)) {
        return LIUQIN_CAM_ERR_INVAL;
    }
    CAM_LOCK_OR_RETURN(LIUQIN_CAM_ERR_UNINIT)
    const int rc = liuqin_cam_set_orientation(&st->pipes[slot], hmirror, vflip);
    if (rc == LIUQIN_CAM_OK) {
        CAM_SYNC_TELEMETRY(st);
    }
    return rc;
}

extern "C" int liuqin_camera_set_exposure_gain(LiuqinCamSensorSlot slot,
                                               LiuqinCamExposureMode ae_mode,
                                               uint32_t exposure_lines,
                                               uint32_t analog_gain)
{
    if (!validSlot(slot)) {
        return LIUQIN_CAM_ERR_INVAL;
    }
    CAM_LOCK_OR_RETURN(LIUQIN_CAM_ERR_UNINIT)
    const int rc = liuqin_cam_set_exposure_gain(&st->pipes[slot], ae_mode,
                                                exposure_lines, analog_gain);
    if (rc == LIUQIN_CAM_OK) {
        CAM_SYNC_TELEMETRY(st);
    }
    return rc;
}

extern "C" int liuqin_camera_queue_buffer(LiuqinCamSensorSlot slot,
                                          uint64_t iova,
                                          uint64_t uv_iova,
                                          uint32_t size_bytes)
{
    if (!validSlot(slot)) {
        return LIUQIN_CAM_ERR_INVAL;
    }
    CAM_LOCK_OR_RETURN(LIUQIN_CAM_ERR_UNINIT)
    return liuqin_cam_ring_queue_buffer(&st->pipes[slot], iova, uv_iova, size_bytes);
}

extern "C" int liuqin_camera_stream_start(LiuqinCamSensorSlot slot)
{
    if (!validSlot(slot)) {
        return LIUQIN_CAM_ERR_INVAL;
    }
    CAM_LOCK_OR_RETURN(LIUQIN_CAM_ERR_UNINIT)
    const int rc = liuqin_cam_stream_start(&st->pipes[slot]);
    CAM_SYNC_TELEMETRY(st);
    return rc;
}

extern "C" int liuqin_camera_stream_stop(LiuqinCamSensorSlot slot)
{
    if (!validSlot(slot)) {
        return LIUQIN_CAM_ERR_INVAL;
    }
    CAM_LOCK_OR_RETURN(LIUQIN_CAM_ERR_UNINIT)
    const int rc = liuqin_cam_stream_stop(&st->pipes[slot]);
    CAM_SYNC_TELEMETRY(st);
    return rc;
}

extern "C" int liuqin_camera_handle_frame_irq(LiuqinCamSensorSlot slot,
                                              uint64_t qtimer_ticks)
{
    if (!validSlot(slot)) {
        return LIUQIN_CAM_ERR_INVAL;
    }
    CAM_LOCK_OR_RETURN(LIUQIN_CAM_ERR_UNINIT)
    const int rc = liuqin_cam_handle_buf_done_irq(&st->pipes[slot], qtimer_ticks);
    CAM_SYNC_TELEMETRY(st);
    return rc;
}

extern "C" int liuqin_camera_dequeue_frame(LiuqinCamSensorSlot slot,
                                           LiuqinCamFrameMeta *out)
{
    if (!out) {
        return LIUQIN_CAM_ERR_NULL;
    }
    if (!validSlot(slot)) {
        return LIUQIN_CAM_ERR_INVAL;
    }
    CAM_LOCK_OR_RETURN(LIUQIN_CAM_ERR_UNINIT)
    return liuqin_cam_ring_dequeue_frame(&st->pipes[slot], out);
}

extern "C" int liuqin_camera_privacy_shutdown_all(void)
{
    CAM_LOCK_OR_RETURN(LIUQIN_CAM_ERR_UNINIT)
    privacyShutdownAllLocked(st);
    CAM_SYNC_TELEMETRY(st);
    return LIUQIN_CAM_OK;
}

extern "C" int liuqin_camera_snapshot(LiuqinCamSensorSlot slot, LiuqinCamSnapshot *out)
{
    if (!out) {
        return LIUQIN_CAM_ERR_NULL;
    }
    if (!validSlot(slot)) {
        return LIUQIN_CAM_ERR_INVAL;
    }
    CAM_LOCK_OR_RETURN(LIUQIN_CAM_ERR_UNINIT)
    liuqin_cam_snapshot(&st->pipes[slot], out);
    return LIUQIN_CAM_OK;
}
