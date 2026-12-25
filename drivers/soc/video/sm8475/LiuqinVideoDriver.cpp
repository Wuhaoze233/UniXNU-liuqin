// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi Pad 6 Pro (liuqin, Qualcomm SM8475 / Iris2 / VPU2) Phase 5 VideoToolbox
// Hardware Video Codec XNU IOKit Driver & Host-Testable C++17 C ABI.
//
// Exposes the `liuqin-iris2-video` XNU IOKit IOService node (video-codec@aa00000,
// PIL PAS_ID=9, qcom/vpu/vpu20_4v.mbn, video_mem@85700000+0x700000, apps_smmu
// SIDs 0x2180/0x2187 mask 0x400, UBWC 4.0 HBB=16) and provides a thread-safe C ABI
// (`liuqin_video_*`) over the pure ISO C11 LiuqinIris2 core.
//
// Keeps static writable __DATA minimal (runtime state heap-allocated via IOMallocData
// under #ifdef KERNEL) and uses ONLY standard XNU Kernel.framework headers so it
// compiles cleanly under arm64e-apple-ios27.0 (-mkernel -Werror) as well as Linux
// C++17 host test harnesses.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "LiuqinIris2.h"

#ifdef KERNEL
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#endif

namespace {

struct VideoDriverState {
    bool            initialized;
    LiuqinIris2Core core;
};

#ifdef KERNEL

/* Minimal static __DATA footprint: pointers only; state lives in IOMallocData. */
IOLock           *gVideoLock = nullptr;
VideoDriverState *gVideo     = nullptr;

IOLock *videoLock()
{
    IOLock *l = __atomic_load_n(&gVideoLock, __ATOMIC_ACQUIRE);
    if (l) {
        return l;
    }
    IOLock *cand = IOLockAlloc();
    if (!cand) {
        return nullptr;
    }
    if (!__atomic_compare_exchange_n(&gVideoLock, &l, cand, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        IOLockFree(cand);
        return l;
    }
    return cand;
}

class ScopedVideoLock {
    IOLock *lock_;
public:
    explicit ScopedVideoLock(IOLock *l) : lock_(l) {
        if (lock_) {
            IOLockLock(lock_);
        }
    }
    ~ScopedVideoLock() {
        if (lock_) {
            IOLockUnlock(lock_);
        }
    }
};

VideoDriverState *ensureStateLocked()
{
    if (!gVideo) {
        void *mem = IOMallocData(sizeof(VideoDriverState));
        if (!mem) {
            return nullptr;
        }
        memset(mem, 0, sizeof(VideoDriverState));
        gVideo = static_cast<VideoDriverState *>(mem);
    }
    return gVideo;
}

void releaseStateLocked()
{
    if (gVideo) {
        IOFreeData(gVideo, sizeof(VideoDriverState));
        gVideo = nullptr;
    }
}

#else // !KERNEL

VideoDriverState  gHostVideoStorage{};
VideoDriverState *gVideo = &gHostVideoStorage;

VideoDriverState *ensureStateLocked()
{
    return gVideo;
}

void releaseStateLocked()
{
    if (gVideo) {
        memset(gVideo, 0, sizeof(*gVideo));
    }
}

#endif // KERNEL

void fillStatusLocked(const VideoDriverState *st, LiuqinVideoStatus *out)
{
    memset(out, 0, sizeof(*out));
    out->pas_id          = LIUQIN_IRIS2_PAS_ID;
    out->mmio_base       = LIUQIN_IRIS2_MMIO_BASE;
    out->video_mem_base  = LIUQIN_IRIS2_VIDEO_MEM_BASE;
    out->video_mem_size  = LIUQIN_IRIS2_VIDEO_MEM_SIZE;
    out->smmu_sid_nonsec = LIUQIN_IRIS2_SMMU_SID_NONSEC;
    out->smmu_sid_cp     = LIUQIN_IRIS2_SMMU_SID_CP;
    out->ubwc_version    = LIUQIN_IRIS2_UBWC_VERSION;

    if (!st || !st->initialized) {
        out->core_state = LIUQIN_IRIS2_CORE_UNINIT;
        return;
    }

    const LiuqinIris2Core &c = st->core;
    out->initialized          = true;
    out->pas_id               = c.hw_cfg.pas_id;
    out->mmio_base            = c.hw_cfg.mmio_base;
    out->video_mem_base       = c.hw_cfg.carveout_base;
    out->video_mem_size       = c.hw_cfg.carveout_size;
    out->smmu_sid_nonsec      = c.hw_cfg.smmu_sid_nonsec;
    out->smmu_sid_cp          = c.hw_cfg.smmu_sid_cp;
    out->hw_version           = c.hw_version;
    out->core_state           = c.state;
    out->active_sessions      = c.active_sessions;
    out->total_mbpf           = c.total_mbpf;
    out->total_mbps           = c.total_mbps;
    out->active_opp_hz        = c.active_opp_hz;
    out->sys_error_count      = c.sys_error_count;
    out->watchdog_count       = c.watchdog_count;
    out->recovery_epoch       = c.recovery_epoch;
    out->total_frames_decoded = c.total_frames_decoded;
    out->total_frames_encoded = c.total_frames_encoded;
    memcpy(out->fw_version, c.fw_version, sizeof(out->fw_version));
    out->fw_version[LIUQIN_IRIS2_FW_VERSION_LEN - 1u] = '\0';
}

} // namespace

#ifdef KERNEL

class LiuqinIris2VideoService : public IOService {
    OSDeclareDefaultStructors(LiuqinIris2VideoService)

    static bool dictPutU32(OSDictionary *dict, const char *key, uint32_t value) {
        OSNumber *num = OSNumber::withNumber(static_cast<unsigned long long>(value), 32);
        const bool ok = num && dict->setObject(key, num);
        OSSafeReleaseNULL(num);
        return ok;
    }

    static bool dictPutU64(OSDictionary *dict, const char *key, uint64_t value) {
        OSNumber *num = OSNumber::withNumber(static_cast<unsigned long long>(value), 64);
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

public:
    void configureService() {
        static const char kSvcName[]    = "liuqin-iris2-video";
        static const char kCompat[]     = "qcom,sm8450-iris";
        static const char kModel[]      = "Xiaomi Pad 6 Pro";
        static const char kSoc[]        = "SM8475";
        static const char kCoreDesc[]   = "Qualcomm Iris2 / VPU2";
        static const char kFwPath[]     = LIUQIN_IRIS2_FW_PATH;
        static const char kCodecs[]     = "H.264,HEVC,HEVC-10bit,VP9";

        setName(kSvcName);
        setProperty("liuqin-iris2-video", kOSBooleanTrue);
        setProperty("compatible", kCompat);
        setProperty("model", kModel);
        setProperty("soc", kSoc);
        setProperty("video-core", kCoreDesc);
        setProperty("firmware-name", kFwPath);
        setProperty("supported-codecs", kCodecs);
        setProperty("mmio-base", static_cast<unsigned long long>(LIUQIN_IRIS2_MMIO_BASE), 64);
        setProperty("mmio-size", static_cast<unsigned long long>(LIUQIN_IRIS2_MMIO_SIZE), 64);
        setProperty("videocc-base", static_cast<unsigned long long>(LIUQIN_IRIS2_VIDEOCC_BASE), 64);
        setProperty("gic-spi", static_cast<unsigned long long>(LIUQIN_IRIS2_GIC_SPI), 32);
        setProperty("pas-id", static_cast<unsigned long long>(LIUQIN_IRIS2_PAS_ID), 32);
        setProperty("video-mem-base", static_cast<unsigned long long>(LIUQIN_IRIS2_VIDEO_MEM_BASE), 64);
        setProperty("video-mem-size", static_cast<unsigned long long>(LIUQIN_IRIS2_VIDEO_MEM_SIZE), 64);
        setProperty("smmu-sid-nonsec", static_cast<unsigned long long>(LIUQIN_IRIS2_SMMU_SID_NONSEC), 32);
        setProperty("smmu-sid-cp", static_cast<unsigned long long>(LIUQIN_IRIS2_SMMU_SID_CP), 32);
        setProperty("smmu-smr-mask", static_cast<unsigned long long>(LIUQIN_IRIS2_SMMU_SMR_MASK), 32);
        setProperty("ubwc-version", static_cast<unsigned long long>(LIUQIN_IRIS2_UBWC_VERSION), 32);
        setProperty("highest-bank-bit", static_cast<unsigned long long>(LIUQIN_IRIS2_UBWC_HIGHEST_BANK_BIT), 32);
        setProperty("ubwc-swizzle", static_cast<unsigned long long>(LIUQIN_IRIS2_UBWC_SWIZZLE), 32);
        setProperty("vpp-pipes", static_cast<unsigned long long>(LIUQIN_IRIS2_NUM_VPP_PIPES), 32);
        setProperty("max-sessions", static_cast<unsigned long long>(LIUQIN_IRIS2_MAX_SESSIONS), 32);
        publishLiveProperties();
    }

    void publishLiveProperties() {
        LiuqinVideoStatus st{};
        (void)liuqin_video_get_status(&st);

        if (OSDictionary *dict = OSDictionary::withCapacity(12)) {
            dictPutU32(dict, "core-state", static_cast<uint32_t>(st.core_state));
            dictPutU32(dict, "hw-version", st.hw_version);
            dictPutU32(dict, "active-sessions", st.active_sessions);
            dictPutU32(dict, "total-mbpf", st.total_mbpf);
            dictPutU32(dict, "total-mbps", st.total_mbps);
            dictPutU32(dict, "active-opp-hz", st.active_opp_hz);
            dictPutU32(dict, "sys-error-count", st.sys_error_count);
            dictPutU32(dict, "watchdog-count", st.watchdog_count);
            dictPutU32(dict, "recovery-epoch", st.recovery_epoch);
            dictPutU64(dict, "frames-decoded", st.total_frames_decoded);
            dictPutU64(dict, "frames-encoded", st.total_frames_encoded);
            if (st.fw_version[0] != '\0') {
                dictPutString(dict, "fw-version", st.fw_version);
            }
            setProperty("Iris2VideoStatus", dict);
            dict->release();
        }
    }

    IOReturn setProperties(OSObject *properties) override {
        OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
        if (!dict) {
            return kIOReturnBadArgument;
        }

        bool handled = false;
        if (OSNumber *toMs = OSDynamicCast(OSNumber, dict->getObject("watchdog-timeout-ms"))) {
            const uint32_t ms = toMs->unsigned32BitValue();
            if (ms < 100u || ms > 30000u) {
                return kIOReturnBadArgument;
            }
            ScopedVideoLock guard(videoLock());
            if (gVideo && gVideo->initialized) {
                gVideo->core.watchdog_timeout_ns = static_cast<uint64_t>(ms) * 1000000ULL;
            }
            handled = true;
        }

        if (OSBoolean *rec = OSDynamicCast(OSBoolean, dict->getObject("force-recover"))) {
            if (rec->getValue()) {
                (void)liuqin_video_recover(1000u, 0ULL);
            }
            handled = true;
        }

        if (dict->getObject("refresh-status") != nullptr) {
            handled = true;
        }

        if (handled) {
            publishLiveProperties();
            return kIOReturnSuccess;
        }
        return kIOReturnUnsupported;
    }

    void free() override {
        IOService::free();
    }
};

OSDefineMetaClassAndStructors(LiuqinIris2VideoService, IOService)

namespace {

LiuqinIris2VideoService *gVideoService = nullptr;

void publishServiceIfPresent()
{
    LiuqinIris2VideoService *svc = __atomic_load_n(&gVideoService, __ATOMIC_ACQUIRE);
    if (svc) {
        svc->publishLiveProperties();
    }
}

} // namespace

#endif // KERNEL

extern "C" {

LiuqinIris2Status liuqin_video_init(const LiuqinVideoDriverConfig *cfg)
{
    if (!cfg) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }

    uint64_t timeoutNs = cfg->watchdog_timeout_ns;

#ifdef KERNEL
    unsigned bootTimeoutMs = 0u;
    if (PE_parse_boot_argn("iris2-timeout-ms", &bootTimeoutMs, sizeof(bootTimeoutMs))) {
        if (bootTimeoutMs >= 100u && bootTimeoutMs <= 30000u) {
            timeoutNs = static_cast<uint64_t>(bootTimeoutMs) * 1000000ULL;
        }
    }
    ScopedVideoLock guard(videoLock());
#endif

    VideoDriverState *st = ensureStateLocked();
    if (!st) {
        return LIUQIN_IRIS2_ERR_NO_MEM;
    }
    memset(st, 0, sizeof(*st));

    const LiuqinIris2MmioIo *mmioPtr = cfg->has_mmio ? &cfg->mmio : nullptr;
    const LiuqinIris2Status rc = liuqin_iris2_core_init(
        &st->core, &cfg->hw_cfg, mmioPtr,
        cfg->ifq_mem, cfg->ifq_mem_bytes, cfg->per_queue_bytes, timeoutNs);
    if (rc != LIUQIN_IRIS2_OK) {
        return rc;
    }

    st->initialized = true;
    return LIUQIN_IRIS2_OK;
}

void liuqin_video_shutdown(void)
{
#ifdef KERNEL
    LiuqinIris2VideoService *svc = nullptr;
    {
        ScopedVideoLock guard(videoLock());
        svc = __atomic_exchange_n(&gVideoService,
                                  static_cast<LiuqinIris2VideoService *>(nullptr),
                                  __ATOMIC_ACQ_REL);
        releaseStateLocked();
    }
    if (svc) {
        svc->release();
    }
#else
    releaseStateLocked();
#endif
}

LiuqinIris2Status liuqin_video_boot_hardware(uint32_t max_poll_iters, uint64_t now_ns)
{
    LiuqinIris2Status rc = LIUQIN_IRIS2_ERR_STATE;
    {
#ifdef KERNEL
        ScopedVideoLock guard(videoLock());
#endif
        if (gVideo && gVideo->initialized) {
            rc = liuqin_iris2_core_boot_hw(&gVideo->core, max_poll_iters, now_ns);
        }
    }
#ifdef KERNEL
    if (rc == LIUQIN_IRIS2_OK) {
        publishServiceIfPresent();
    }
#endif
    return rc;
}

LiuqinIris2Status liuqin_video_calc_surface(uint32_t width,
                                            uint32_t height,
                                            LiuqinIris2PixelFormat fmt,
                                            LiuqinIris2SurfaceLayout *out_layout)
{
    return liuqin_iris2_calc_surface_layout(width, height, fmt, out_layout);
}

LiuqinIris2Status liuqin_video_validate_caps(const LiuqinIris2StreamConfig *cfg,
                                             LiuqinIris2CapCheckResult *out_res)
{
    return liuqin_iris2_validate_stream_caps(cfg, out_res);
}

LiuqinIris2Status liuqin_video_session_open(const LiuqinIris2StreamConfig *cfg,
                                            uint64_t now_ns,
                                            uint32_t *out_session_id)
{
    if (!cfg || !out_session_id) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
    LiuqinIris2Status rc = LIUQIN_IRIS2_ERR_STATE;
    {
#ifdef KERNEL
        ScopedVideoLock guard(videoLock());
#endif
        if (gVideo && gVideo->initialized) {
            rc = liuqin_iris2_session_open(&gVideo->core, cfg, now_ns, out_session_id);
        }
    }
#ifdef KERNEL
    if (rc == LIUQIN_IRIS2_OK) {
        publishServiceIfPresent();
    }
#endif
    return rc;
}

LiuqinIris2Status liuqin_video_session_load(uint32_t session_id, uint64_t now_ns)
{
    LiuqinIris2Status rc = LIUQIN_IRIS2_ERR_STATE;
    {
#ifdef KERNEL
        ScopedVideoLock guard(videoLock());
#endif
        if (gVideo && gVideo->initialized) {
            rc = liuqin_iris2_session_load_resources(&gVideo->core, session_id, now_ns);
        }
    }
#ifdef KERNEL
    if (rc == LIUQIN_IRIS2_OK) {
        publishServiceIfPresent();
    }
#endif
    return rc;
}

LiuqinIris2Status liuqin_video_session_start(uint32_t session_id, uint64_t now_ns)
{
    LiuqinIris2Status rc = LIUQIN_IRIS2_ERR_STATE;
    {
#ifdef KERNEL
        ScopedVideoLock guard(videoLock());
#endif
        if (gVideo && gVideo->initialized) {
            rc = liuqin_iris2_session_start(&gVideo->core, session_id, now_ns);
        }
    }
#ifdef KERNEL
    if (rc == LIUQIN_IRIS2_OK) {
        publishServiceIfPresent();
    }
#endif
    return rc;
}

LiuqinIris2Status liuqin_video_session_queue_input(const LiuqinIris2BufferCmd *cmd, uint64_t now_ns)
{
    if (!cmd) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
#ifdef KERNEL
    ScopedVideoLock guard(videoLock());
#endif
    if (!gVideo || !gVideo->initialized) {
        return LIUQIN_IRIS2_ERR_STATE;
    }
    return liuqin_iris2_session_queue_input(&gVideo->core, cmd, now_ns);
}

LiuqinIris2Status liuqin_video_session_queue_output(const LiuqinIris2BufferCmd *cmd, uint64_t now_ns)
{
    if (!cmd) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
#ifdef KERNEL
    ScopedVideoLock guard(videoLock());
#endif
    if (!gVideo || !gVideo->initialized) {
        return LIUQIN_IRIS2_ERR_STATE;
    }
    return liuqin_iris2_session_queue_output(&gVideo->core, cmd, now_ns);
}

LiuqinIris2Status liuqin_video_session_flush(uint32_t session_id,
                                             uint32_t flush_type,
                                             uint64_t now_ns)
{
    LiuqinIris2Status rc = LIUQIN_IRIS2_ERR_STATE;
    {
#ifdef KERNEL
        ScopedVideoLock guard(videoLock());
#endif
        if (gVideo && gVideo->initialized) {
            rc = liuqin_iris2_session_flush(&gVideo->core, session_id, flush_type, now_ns);
        }
    }
#ifdef KERNEL
    if (rc == LIUQIN_IRIS2_OK) {
        publishServiceIfPresent();
    }
#endif
    return rc;
}

LiuqinIris2Status liuqin_video_session_reconfigure(uint32_t session_id, uint64_t now_ns)
{
    LiuqinIris2Status rc = LIUQIN_IRIS2_ERR_STATE;
    {
#ifdef KERNEL
        ScopedVideoLock guard(videoLock());
#endif
        if (gVideo && gVideo->initialized) {
            rc = liuqin_iris2_session_reconfigure(&gVideo->core, session_id, now_ns);
        }
    }
#ifdef KERNEL
    if (rc == LIUQIN_IRIS2_OK) {
        publishServiceIfPresent();
    }
#endif
    return rc;
}

LiuqinIris2Status liuqin_video_session_stop(uint32_t session_id, uint64_t now_ns)
{
    LiuqinIris2Status rc = LIUQIN_IRIS2_ERR_STATE;
    {
#ifdef KERNEL
        ScopedVideoLock guard(videoLock());
#endif
        if (gVideo && gVideo->initialized) {
            rc = liuqin_iris2_session_stop(&gVideo->core, session_id, now_ns);
        }
    }
#ifdef KERNEL
    if (rc == LIUQIN_IRIS2_OK) {
        publishServiceIfPresent();
    }
#endif
    return rc;
}

LiuqinIris2Status liuqin_video_session_close(uint32_t session_id, uint64_t now_ns)
{
    LiuqinIris2Status rc = LIUQIN_IRIS2_ERR_STATE;
    {
#ifdef KERNEL
        ScopedVideoLock guard(videoLock());
#endif
        if (gVideo && gVideo->initialized) {
            rc = liuqin_iris2_session_close(&gVideo->core, session_id, now_ns);
        }
    }
#ifdef KERNEL
    if (rc == LIUQIN_IRIS2_OK) {
        publishServiceIfPresent();
    }
#endif
    return rc;
}

LiuqinIris2Status liuqin_video_process_messages(uint64_t now_ns, uint32_t *out_count)
{
    uint32_t count = 0u;
    LiuqinIris2Status rc = LIUQIN_IRIS2_ERR_STATE;
    {
#ifdef KERNEL
        ScopedVideoLock guard(videoLock());
#endif
        if (gVideo && gVideo->initialized) {
            rc = liuqin_iris2_core_process_all_msgs(&gVideo->core, now_ns, &count);
        }
    }
    if (out_count) {
        *out_count = count;
    }
#ifdef KERNEL
    if (count > 0u) {
        publishServiceIfPresent();
    }
#endif
    return rc;
}

LiuqinIris2Status liuqin_video_handle_irq(uint64_t now_ns,
                                          uint32_t *out_msgs_processed,
                                          bool *out_watchdog_tripped)
{
    uint32_t msgs = 0u;
    bool wd = false;
    LiuqinIris2Status rc = LIUQIN_IRIS2_ERR_STATE;
    {
#ifdef KERNEL
        ScopedVideoLock guard(videoLock());
#endif
        if (gVideo && gVideo->initialized) {
            rc = liuqin_iris2_core_handle_irq(&gVideo->core, now_ns, &msgs, &wd);
        }
    }
    if (out_msgs_processed) {
        *out_msgs_processed = msgs;
    }
    if (out_watchdog_tripped) {
        *out_watchdog_tripped = wd;
    }
#ifdef KERNEL
    if (msgs > 0u || wd) {
        publishServiceIfPresent();
    }
#endif
    return rc;
}

LiuqinIris2Status liuqin_video_poll_watchdog(uint64_t now_ns, bool *out_tripped)
{
    bool tripped = false;
    LiuqinIris2Status rc = LIUQIN_IRIS2_ERR_STATE;
    {
#ifdef KERNEL
        ScopedVideoLock guard(videoLock());
#endif
        if (gVideo && gVideo->initialized) {
            rc = liuqin_iris2_core_poll_watchdog(&gVideo->core, now_ns, &tripped);
        }
    }
    if (out_tripped) {
        *out_tripped = tripped;
    }
#ifdef KERNEL
    if (tripped) {
        publishServiceIfPresent();
    }
#endif
    return rc;
}

LiuqinIris2Status liuqin_video_recover(uint32_t max_poll_iters, uint64_t now_ns)
{
    LiuqinIris2Status rc = LIUQIN_IRIS2_ERR_STATE;
    {
#ifdef KERNEL
        ScopedVideoLock guard(videoLock());
#endif
        if (gVideo && gVideo->initialized) {
            rc = liuqin_iris2_core_recover(&gVideo->core, max_poll_iters, now_ns);
        }
    }
#ifdef KERNEL
    publishServiceIfPresent();
#endif
    return rc;
}

LiuqinIris2Status liuqin_video_get_status(LiuqinVideoStatus *out_status)
{
    if (!out_status) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
#ifdef KERNEL
    ScopedVideoLock guard(videoLock());
#endif
    if (!gVideo || !gVideo->initialized) {
        fillStatusLocked(nullptr, out_status);
        return LIUQIN_IRIS2_ERR_STATE;
    }
    fillStatusLocked(gVideo, out_status);
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2Status liuqin_video_get_session_info(uint32_t session_id,
                                                LiuqinIris2Session *out_session)
{
    if (!out_session || session_id == 0u) {
        return LIUQIN_IRIS2_ERR_INVALID_ARG;
    }
#ifdef KERNEL
    ScopedVideoLock guard(videoLock());
#endif
    if (!gVideo || !gVideo->initialized) {
        return LIUQIN_IRIS2_ERR_STATE;
    }
    const LiuqinIris2Session *s = liuqin_iris2_session_find(&gVideo->core, session_id);
    if (!s) {
        return LIUQIN_IRIS2_ERR_NO_SESSION;
    }
    *out_session = *s;
    return LIUQIN_IRIS2_OK;
}

LiuqinIris2IfaceQueues *liuqin_video_get_ifaceq_for_test(void)
{
#ifdef KERNEL
    return nullptr;
#else
    if (!gVideo || !gVideo->initialized) {
        return nullptr;
    }
    return &gVideo->core.ifq;
#endif
}

#ifdef KERNEL
void liuqin_video_start_service(const LiuqinVideoDriverConfig *cfg)
{
    if (cfg) {
        if (liuqin_video_init(cfg) != LIUQIN_IRIS2_OK) {
            return;
        }
    }
    if (__atomic_load_n(&gVideoService, __ATOMIC_ACQUIRE) != nullptr) {
        return;
    }
    LiuqinIris2VideoService *svc = OSTypeAlloc(LiuqinIris2VideoService);
    if (!svc) {
        return;
    }
    if (!svc->init()) {
        svc->release();
        return;
    }
    svc->configureService();
    LiuqinIris2VideoService *expected = nullptr;
    if (!__atomic_compare_exchange_n(&gVideoService, &expected, svc, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        svc->release();
        return;
    }
    svc->registerService();
    IOLog("LQ103 IRIS2_VIDEO ready mmio=0x%08llx pas=%u ubwc=%u\n",
          static_cast<unsigned long long>(LIUQIN_IRIS2_MMIO_BASE),
          LIUQIN_IRIS2_PAS_ID,
          LIUQIN_IRIS2_UBWC_VERSION);
}
#endif // KERNEL

} // extern "C"
