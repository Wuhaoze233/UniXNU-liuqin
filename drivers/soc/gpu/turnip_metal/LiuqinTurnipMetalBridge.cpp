// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi Pad 6 Pro (liuqin, Qualcomm SM8475 / Adreno 730.1) Phase 3 TurnipMetal Bridge.
//
// Exposes the `liuqin-turnip-metal` XNU IOKit IOService node (chip ID 0x07030001,
// 2 MiB on-chip GMEM, UBWC 4.0, 4 KiB GPU SMMU, Write-Combining sync metadata) and
// provides a thread-safe C ABI for direct-dispatch command submission, timeline fence
// retirement, and GPU hang watchdog recovery.
//
// Keeps static writable __DATA minimal (runtime state heap-allocated via IOMallocData
// under #ifdef KERNEL) and uses ONLY standard XNU Kernel.framework headers so it compiles
// cleanly under arm64e-apple-ios27.0 (-mkernel -Werror) as well as Linux C++17 host tests.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "LiuqinTurnipAbi.h"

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

struct TurnipBridgeState {
    bool              initialized;
    LiuqinTurnipQueue queue;
    uint64_t          doorbellWrites;
    uint64_t          hwResetCalls;
};

/* Minimal static __DATA footprint: pointers + tiny hook table only. */
LiuqinTurnipHwHooks gHooks{};

#ifdef KERNEL

IOLock *gBridgeLock = nullptr;
TurnipBridgeState *gBridge = nullptr;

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

TurnipBridgeState *ensureStateLocked()
{
    if (!gBridge) {
        void *mem = IOMallocData(sizeof(TurnipBridgeState));
        if (!mem) {
            return nullptr;
        }
        memset(mem, 0, sizeof(TurnipBridgeState));
        gBridge = static_cast<TurnipBridgeState *>(mem);
    }
    return gBridge;
}

void releaseStateLocked()
{
    if (gBridge) {
        IOFreeData(gBridge, sizeof(TurnipBridgeState));
        gBridge = nullptr;
    }
}

#else // !KERNEL

TurnipBridgeState gHostBridgeStorage{};
TurnipBridgeState *gBridge = &gHostBridgeStorage;

TurnipBridgeState *ensureStateLocked()
{
    return gBridge;
}

void releaseStateLocked()
{
    if (gBridge) {
        memset(gBridge, 0, sizeof(*gBridge));
    }
}

#endif // KERNEL

void fillStatusLocked(const TurnipBridgeState *st, LiuqinTurnipBridgeStatus *out)
{
    memset(out, 0, sizeof(*out));
    out->chip_id        = LIUQIN_GPU_CHIP_ID;
    out->gmem_size      = LIUQIN_GPU_GMEM_SIZE;
    out->ubwc_version   = LIUQIN_GPU_UBWC_VERSION;
    out->smmu_page_size = LIUQIN_GPU_SMMU_PAGE_SIZE;

    if (!st || !st->initialized) {
        out->gpu_state = LIUQIN_GPU_STATE_UNINIT;
        return;
    }

    out->initialized            = true;
    out->gpu_state              = st->queue.gpu_state;
    out->completed_hw_seq       = st->queue.completed_hw_seq;
    out->last_dispatched_hw_seq = st->queue.last_dispatched_hw_seq;
    out->last_faulted_fence     = st->queue.last_faulted_fence;
    out->rb_wptr                = st->queue.ring.rb_wptr;
    out->rb_rptr                = st->queue.ring.rb_rptr;
    out->active_contexts        = st->queue.active_contexts;
    out->pending_count          = st->queue.pending_count;
    out->inflight_count         = st->queue.inflight_count;
    out->hang_count             = st->queue.hang_count;
    out->recovery_count         = st->queue.recovery_count;
    out->recovery_epoch         = st->queue.recovery_epoch;
    out->doorbell_writes        = st->doorbellWrites;
    out->hw_reset_calls         = st->hwResetCalls;
}

} // namespace

#ifdef KERNEL

class LiuqinTurnipMetalService : public IOService {
    OSDeclareDefaultStructors(LiuqinTurnipMetalService)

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
        setName("LiuqinTurnipMetal");
        setProperty("liuqin-turnip-metal", kOSBooleanTrue);
        setProperty("compatible", "qcom,liuqin-turnip-metal");
        setProperty("model", "Xiaomi Pad 6 Pro");
        setProperty("soc", "SM8475");
        setProperty("gpu-name", "Qualcomm Adreno 730.1");
        setProperty("MetalPluginName", "TurnipMetal");
        setProperty("ShaderCompilerIPC", "out-of-process-v1");
        setProperty("gpu-chip-id", static_cast<unsigned long long>(LIUQIN_GPU_CHIP_ID), 32);
        setProperty("gpu-fw-chip-id", static_cast<unsigned long long>(LIUQIN_GPU_FW_CHIP_ID), 32);
        setProperty("gpu-mmio-base", static_cast<unsigned long long>(LIUQIN_GPU_MMIO_BASE), 64);
        setProperty("gmem-base", static_cast<unsigned long long>(LIUQIN_GPU_GMEM_BASE), 64);
        setProperty("gmem-size", static_cast<unsigned long long>(LIUQIN_GPU_GMEM_SIZE), 32);
        setProperty("smmu-base", static_cast<unsigned long long>(LIUQIN_GPU_SMMU_BASE), 64);
        setProperty("smmu-page-size", static_cast<unsigned long long>(LIUQIN_GPU_SMMU_PAGE_SIZE), 32);
        setProperty("ubwc-version", static_cast<unsigned long long>(LIUQIN_GPU_UBWC_VERSION), 32);
        setProperty("highest-bank-bit", static_cast<unsigned long long>(LIUQIN_GPU_HIGHEST_BANK_BIT), 32);
        setProperty("ubwc-swizzle", static_cast<unsigned long long>(LIUQIN_GPU_UBWC_SWIZZLE), 32);
        setProperty("macrotile-mode", static_cast<unsigned long long>(LIUQIN_GPU_MACROTILE_MODE), 32);
        setProperty("wc-sync-required", kOSBooleanTrue);
        publishLiveProperties();
    }

    void publishLiveProperties() {
        LiuqinTurnipBridgeStatus st{};
        (void)liuqin_turnip_bridge_get_status(&st);

        if (OSDictionary *dict = OSDictionary::withCapacity(14)) {
            dictPutU32(dict, "gpu-chip-id", st.chip_id);
            dictPutU32(dict, "gpu-state", static_cast<uint32_t>(st.gpu_state));
            dictPutU64(dict, "completed-hw-seq", st.completed_hw_seq);
            dictPutU64(dict, "dispatched-hw-seq", st.last_dispatched_hw_seq);
            dictPutU64(dict, "faulted-fence", st.last_faulted_fence);
            dictPutU32(dict, "rb-wptr", st.rb_wptr);
            dictPutU32(dict, "rb-rptr", st.rb_rptr);
            dictPutU32(dict, "active-contexts", st.active_contexts);
            dictPutU32(dict, "pending-count", st.pending_count);
            dictPutU32(dict, "inflight-count", st.inflight_count);
            dictPutU32(dict, "hang-count", st.hang_count);
            dictPutU32(dict, "recovery-count", st.recovery_count);
            dictPutU32(dict, "recovery-epoch", st.recovery_epoch);
            dictPutString(dict, "dispatch-mode", "direct-ring-pm4-type7");
            setProperty("TurnipMetalStatus", dict);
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
            if (ms < 50u || ms > 30000u) {
                return kIOReturnBadArgument;
            }
            ScopedBridgeLock guard(bridgeLock());
            if (gBridge && gBridge->initialized) {
                gBridge->queue.default_timeout_ns = static_cast<uint64_t>(ms) * 1000000ULL;
                if (gBridge->queue.watchdog_stall_ns > gBridge->queue.default_timeout_ns) {
                    gBridge->queue.watchdog_stall_ns = gBridge->queue.default_timeout_ns;
                }
            }
            handled = true;
        }

        if (OSBoolean *rst = OSDynamicCast(OSBoolean, dict->getObject("force-reset"))) {
            if (rst->getValue()) {
                LiuqinTurnipHwHooks hooks{};
                LiuqinTurnipStatus bst = LIUQIN_TURNIP_ERR_STATE;
                {
                    ScopedBridgeLock guard(bridgeLock());
                    hooks = gHooks;
                    if (gBridge && gBridge->initialized) {
                        bst = liuqin_turnip_queue_begin_reset(&gBridge->queue, nullptr);
                    }
                }
                if (bst == LIUQIN_TURNIP_OK) {
                    int hwRc = 0;
                    if (hooks.hw_reset) {
                        hwRc = hooks.hw_reset(hooks.ctx);
                    }
                    ScopedBridgeLock guard(bridgeLock());
                    if (gBridge && gBridge->initialized) {
                        gBridge->hwResetCalls++;
                        if (hwRc == 0) {
                            (void)liuqin_turnip_queue_complete_reset(&gBridge->queue, 0ULL);
                        }
                    }
                }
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

OSDefineMetaClassAndStructors(LiuqinTurnipMetalService, IOService)

namespace {

LiuqinTurnipMetalService *gTurnipService = nullptr;

void publishServiceIfPresent()
{
    LiuqinTurnipMetalService *svc = __atomic_load_n(&gTurnipService, __ATOMIC_ACQUIRE);
    if (svc) {
        svc->publishLiveProperties();
    }
}

} // namespace

#endif // KERNEL

extern "C" {

LiuqinTurnipStatus liuqin_turnip_bridge_init(const LiuqinTurnipBridgeConfig *cfg)
{
    if (!cfg) {
        return LIUQIN_TURNIP_ERR_INVALID_ARG;
    }

    uint64_t timeoutNs = cfg->watchdog_timeout_ns;
    uint64_t stallNs   = cfg->watchdog_stall_ns;

#ifdef KERNEL
    unsigned bootTimeoutMs = 0u;
    if (PE_parse_boot_argn("turnip-timeout-ms", &bootTimeoutMs, sizeof(bootTimeoutMs))) {
        if (bootTimeoutMs >= 50u && bootTimeoutMs <= 30000u) {
            timeoutNs = static_cast<uint64_t>(bootTimeoutMs) * 1000000ULL;
        }
    }
    ScopedBridgeLock guard(bridgeLock());
#endif

    TurnipBridgeState *st = ensureStateLocked();
    if (!st) {
        return LIUQIN_TURNIP_ERR_NO_MEM;
    }

    memset(st, 0, sizeof(*st));
    const LiuqinTurnipStatus qst =
        liuqin_turnip_queue_init(&st->queue, &cfg->ring_cfg, timeoutNs, stallNs);
    if (qst != LIUQIN_TURNIP_OK) {
        return qst;
    }
    st->initialized = true;
    return LIUQIN_TURNIP_OK;
}

void liuqin_turnip_bridge_shutdown(void)
{
#ifdef KERNEL
    LiuqinTurnipMetalService *svc = nullptr;
    {
        ScopedBridgeLock guard(bridgeLock());
        svc = __atomic_exchange_n(&gTurnipService,
                                  static_cast<LiuqinTurnipMetalService *>(nullptr),
                                  __ATOMIC_ACQ_REL);
        releaseStateLocked();
        memset(&gHooks, 0, sizeof(gHooks));
    }
    if (svc) {
        svc->release();
    }
#else
    releaseStateLocked();
    memset(&gHooks, 0, sizeof(gHooks));
#endif
}

void liuqin_turnip_bridge_set_hooks(const LiuqinTurnipHwHooks *hooks)
{
#ifdef KERNEL
    ScopedBridgeLock guard(bridgeLock());
#endif
    if (hooks) {
        gHooks = *hooks;
    } else {
        memset(&gHooks, 0, sizeof(gHooks));
    }
}

LiuqinTurnipStatus liuqin_turnip_bridge_create_context(uint32_t pid,
                                                       LiuqinTurnipPriority priority,
                                                       uint32_t *out_ctx_id)
{
    if (!out_ctx_id) {
        return LIUQIN_TURNIP_ERR_INVALID_ARG;
    }
    LiuqinTurnipStatus st = LIUQIN_TURNIP_ERR_STATE;
    {
#ifdef KERNEL
        ScopedBridgeLock guard(bridgeLock());
#endif
        if (gBridge && gBridge->initialized) {
            st = liuqin_turnip_ctx_create(&gBridge->queue, pid, priority, out_ctx_id);
        }
    }
#ifdef KERNEL
    if (st == LIUQIN_TURNIP_OK) {
        publishServiceIfPresent();
    }
#endif
    return st;
}

LiuqinTurnipStatus liuqin_turnip_bridge_destroy_context(uint32_t ctx_id)
{
    LiuqinTurnipStatus st = LIUQIN_TURNIP_ERR_STATE;
    {
#ifdef KERNEL
        ScopedBridgeLock guard(bridgeLock());
#endif
        if (gBridge && gBridge->initialized) {
            st = liuqin_turnip_ctx_destroy(&gBridge->queue, ctx_id);
        }
    }
#ifdef KERNEL
    if (st == LIUQIN_TURNIP_OK) {
        publishServiceIfPresent();
    }
#endif
    return st;
}

LiuqinTurnipStatus liuqin_turnip_bridge_submit(const LiuqinTurnipSubmitReq *req,
                                               uint64_t now_ns,
                                               uint64_t *out_fence)
{
    if (!req || !out_fence) {
        return LIUQIN_TURNIP_ERR_INVALID_ARG;
    }
    LiuqinTurnipStatus st = LIUQIN_TURNIP_ERR_STATE;
    {
#ifdef KERNEL
        ScopedBridgeLock guard(bridgeLock());
#endif
        if (gBridge && gBridge->initialized) {
            st = liuqin_turnip_queue_submit(&gBridge->queue, req, now_ns, out_fence);
        }
    }
#ifdef KERNEL
    if (st == LIUQIN_TURNIP_OK) {
        publishServiceIfPresent();
    }
#endif
    return st;
}

bool liuqin_turnip_bridge_fence_signaled(uint64_t fence)
{
#ifdef KERNEL
    ScopedBridgeLock guard(bridgeLock());
#endif
    if (!gBridge || !gBridge->initialized) {
        return false;
    }
    return liuqin_turnip_queue_fence_signaled(&gBridge->queue, fence);
}

LiuqinTurnipStatus liuqin_turnip_bridge_dispatch_pending(uint64_t now_ns,
                                                         uint32_t *out_dispatched)
{
    if (out_dispatched) {
        *out_dispatched = 0u;
    }

    uint32_t dispatched = 0u;
    uint32_t latestWptr = 0u;
    bool ringTouched = false;
    LiuqinTurnipHwHooks hooks{};
    LiuqinTurnipStatus finalSt = LIUQIN_TURNIP_OK;

    {
#ifdef KERNEL
        ScopedBridgeLock guard(bridgeLock());
#endif
        if (!gBridge || !gBridge->initialized) {
            return LIUQIN_TURNIP_ERR_STATE;
        }
        hooks = gHooks;

        for (uint32_t iter = 0u; iter < LIUQIN_TURNIP_MAX_PENDING; ++iter) {
            uint64_t fence = 0ULL;
            uint64_t hwSeq = 0ULL;
            uint32_t newWptr = 0u;
            const LiuqinTurnipStatus dst =
                liuqin_turnip_queue_dispatch_one(&gBridge->queue, now_ns, &fence, &hwSeq, &newWptr);
            if (dst == LIUQIN_TURNIP_OK) {
                if (fence == 0ULL) {
                    break;
                }
                dispatched++;
                latestWptr  = newWptr;
                ringTouched = true;
            } else if (dst == LIUQIN_TURNIP_ERR_RING_FULL || dst == LIUQIN_TURNIP_ERR_QUEUE_FULL) {
                if (dispatched == 0u) {
                    finalSt = dst;
                }
                break;
            } else {
                finalSt = dst;
                break;
            }
        }

        if (ringTouched) {
            gBridge->doorbellWrites++;
        }
    }

    /* Flush Write-Combining ring writes and ring CP_RB_WPTR outside lock */
    if (ringTouched) {
        if (hooks.wc_barrier) {
            hooks.wc_barrier(hooks.ctx);
        }
        if (hooks.ring_doorbell) {
            hooks.ring_doorbell(latestWptr, hooks.ctx);
        }
    }

    if (out_dispatched) {
        *out_dispatched = dispatched;
    }
#ifdef KERNEL
    if (ringTouched) {
        publishServiceIfPresent();
    }
#endif
    return finalSt;
}

LiuqinTurnipStatus liuqin_turnip_bridge_poll_fences(uint64_t now_ns,
                                                    uint32_t *out_retired)
{
    if (out_retired) {
        *out_retired = 0u;
    }

    LiuqinTurnipHwHooks hooks{};
    {
#ifdef KERNEL
        ScopedBridgeLock guard(bridgeLock());
#endif
        if (!gBridge || !gBridge->initialized) {
            return LIUQIN_TURNIP_ERR_STATE;
        }
        hooks = gHooks;
    }

    uint32_t hwRptr  = 0u;
    uint64_t hwFence = 0ULL;
    bool haveHw = false;
    if (hooks.read_rptr_fence) {
        if (hooks.read_rptr_fence(&hwRptr, &hwFence, hooks.ctx) != 0) {
            return LIUQIN_TURNIP_ERR_STATE;
        }
        haveHw = true;
    }

    LiuqinTurnipStatus st = LIUQIN_TURNIP_OK;
    uint32_t retired = 0u;
    {
#ifdef KERNEL
        ScopedBridgeLock guard(bridgeLock());
#endif
        if (!gBridge || !gBridge->initialized) {
            return LIUQIN_TURNIP_ERR_STATE;
        }
        if (haveHw) {
            st = liuqin_turnip_queue_retire(&gBridge->queue, hwFence, hwRptr, now_ns, &retired);
        }
    }

    if (out_retired) {
        *out_retired = retired;
    }
#ifdef KERNEL
    if (retired > 0u) {
        publishServiceIfPresent();
    }
#endif
    return st;
}

LiuqinTurnipStatus liuqin_turnip_bridge_check_hang_and_recover(uint64_t now_ns,
                                                               LiuqinTurnipHangInfo *out_hang,
                                                               bool *out_recovered)
{
    if (out_hang) {
        memset(out_hang, 0, sizeof(*out_hang));
    }
    if (out_recovered) {
        *out_recovered = false;
    }

    LiuqinTurnipHwHooks hooks{};
    uint32_t observedRptr = 0u;
    uint64_t observedFence = 0ULL;

    {
#ifdef KERNEL
        ScopedBridgeLock guard(bridgeLock());
#endif
        if (!gBridge || !gBridge->initialized) {
            return LIUQIN_TURNIP_ERR_STATE;
        }
        hooks        = gHooks;
        observedRptr = gBridge->queue.ring.rb_rptr;
    }

    if (hooks.read_rptr_fence) {
        if (hooks.read_rptr_fence(&observedRptr, &observedFence, hooks.ctx) != 0) {
            return LIUQIN_TURNIP_ERR_STATE;
        }
    }

    LiuqinTurnipHangInfo hang{};
    LiuqinTurnipStatus wst = LIUQIN_TURNIP_OK;
    bool needHwReset = false;

    {
#ifdef KERNEL
        ScopedBridgeLock guard(bridgeLock());
#endif
        if (!gBridge || !gBridge->initialized) {
            return LIUQIN_TURNIP_ERR_STATE;
        }
        wst = liuqin_turnip_queue_poll_watchdog(&gBridge->queue, now_ns, observedRptr, &hang);
        if (wst == LIUQIN_TURNIP_ERR_GPU_HUNG) {
            const LiuqinTurnipStatus bst =
                liuqin_turnip_queue_begin_reset(&gBridge->queue, nullptr);
            if (bst == LIUQIN_TURNIP_OK) {
                needHwReset = true;
            } else {
                wst = bst;
            }
        }
    }

    if (out_hang) {
        *out_hang = hang;
    }

    if (!needHwReset) {
        return wst;
    }

    /* Invoke platform GPU/GMU hardware reset outside the lock */
    int hwResetRc = 0;
    if (hooks.hw_reset) {
        hwResetRc = hooks.hw_reset(hooks.ctx);
    }

    LiuqinTurnipStatus cst = LIUQIN_TURNIP_ERR_RECOVERY;
    {
#ifdef KERNEL
        ScopedBridgeLock guard(bridgeLock());
#endif
        if (!gBridge || !gBridge->initialized) {
            return LIUQIN_TURNIP_ERR_STATE;
        }
        gBridge->hwResetCalls++;
        if (hwResetRc == 0) {
            cst = liuqin_turnip_queue_complete_reset(&gBridge->queue, now_ns);
        }
    }

    if (cst == LIUQIN_TURNIP_OK && out_recovered) {
        *out_recovered = true;
    }
#ifdef KERNEL
    publishServiceIfPresent();
#endif
    return (cst == LIUQIN_TURNIP_OK) ? LIUQIN_TURNIP_OK : cst;
}

LiuqinTurnipStatus liuqin_turnip_bridge_get_status(LiuqinTurnipBridgeStatus *out_status)
{
    if (!out_status) {
        return LIUQIN_TURNIP_ERR_INVALID_ARG;
    }
#ifdef KERNEL
    ScopedBridgeLock guard(bridgeLock());
#endif
    if (!gBridge || !gBridge->initialized) {
        fillStatusLocked(nullptr, out_status);
        return LIUQIN_TURNIP_ERR_STATE;
    }
    fillStatusLocked(gBridge, out_status);
    return LIUQIN_TURNIP_OK;
}

#ifdef KERNEL
void liuqin_turnip_bridge_start_service(const LiuqinTurnipBridgeConfig *cfg)
{
    if (cfg) {
        if (liuqin_turnip_bridge_init(cfg) != LIUQIN_TURNIP_OK) {
            return;
        }
    }
    if (__atomic_load_n(&gTurnipService, __ATOMIC_ACQUIRE) != nullptr) {
        return;
    }
    LiuqinTurnipMetalService *svc = OSTypeAlloc(LiuqinTurnipMetalService);
    if (!svc) {
        return;
    }
    if (!svc->init()) {
        svc->release();
        return;
    }
    svc->configureService();
    LiuqinTurnipMetalService *expected = nullptr;
    if (!__atomic_compare_exchange_n(&gTurnipService, &expected, svc, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        svc->release();
        return;
    }
    svc->registerService();
    IOLog("LQ103 TURNIP_METAL ready chip=0x%08x gmem=%u ubwc=%u\n",
          LIUQIN_GPU_CHIP_ID,
          LIUQIN_GPU_GMEM_SIZE,
          LIUQIN_GPU_UBWC_VERSION);
}
#endif // KERNEL

} // extern "C"
