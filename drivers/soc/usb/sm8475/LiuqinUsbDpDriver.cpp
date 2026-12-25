// SPDX-License-Identifier: BSD-2-Clause-Patent
// Qualcomm SM8475 (Xiaomi Pad 6 Pro, liuqin) Phase 5 USB 3.0 + DisplayPort Alt Mode
// XNU IOKit IOService driver shell and host-testable C++17 controller facade.
//
// Coordinates:
//   - PMIC GLINK USBC_PAN (32780) Alt Mode & USBC (32779) UCSI wire dispatch
//   - I2C5 (0x00994000) FSA4480 (0x42) SBU/AUX & Audio Mux + NXP eUSB2 (0x4f) repeater
//   - DWC3 (0x0a600000) + QSCRATCH (0x0a6f8800) dual-role Host/Device switching
//   - QMP USB3/DP Combo PHY (0x088e8000, USB3 SERDES +0x1000 = 0x088e9000) lane split
//   - MDSS DP0 (0x0ae90000) external DisplayPort 1.4 link configuration
//
// Keeps static __DATA minimal (16 bytes under KERNEL; runtime state lives inside the
// OSTypeAlloc'd LiuqinUsbDpService instance) and uses ONLY standard XNU Kernel.framework
// headers so it compiles cleanly under arm64e-apple-ios27.0 (-mkernel -Werror) as well
// as Linux C++17 host test harnesses.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

extern "C" {
#include "LiuqinUsbTypeC.h"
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

static uint32_t readLe32(const uint8_t *p)
{
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

// Shared, zero-allocation controller core used by both XNU KERNEL and C++17 host tests.
struct LiuqinUsbDpController {
    LiuqinUsbDpSequencer seq{};
    bool dpConnectedLatched = false;
    bool hasUcsiStatus = false;
    LiuqinUcsiConnectorStatus lastUcsiStatus{};
    LiuqinAltmodeEvent lastAltmode{};
    uint32_t altmodeFrames = 0u;
    uint32_t ucsiFrames = 0u;

    int init(const GeniIo *i2c5Io,
             const LiuqinUsbMmioIo *dwc3Io,
             const LiuqinUsbMmioIo *qscratchIo,
             const LiuqinUsbMmioIo *qmpIo,
             const LiuqinUsbMmioIo *dpIo,
             bool swapSbuLanes,
             bool defaultRoleHost,
             LiuqinUsbDelayUsFn delayUs,
             void *delayCtx)
    {
        dpConnectedLatched = false;
        hasUcsiStatus = false;
        memset(&lastUcsiStatus, 0, sizeof(lastUcsiStatus));
        memset(&lastAltmode, 0, sizeof(lastAltmode));
        altmodeFrames = 0u;
        ucsiFrames = 0u;

        return liuqin_usbdp_seq_init(&seq, i2c5Io, dwc3Io, qscratchIo, qmpIo, dpIo,
                                     swapSbuLanes, defaultRoleHost, delayUs, delayCtx);
    }

    int feedGlinkFrame(const uint8_t *frame, size_t len)
    {
        if (!frame) {
            return LIUQIN_USB_ERR_NULL;
        }
        if (!seq.initialized) {
            return LIUQIN_USB_ERR_UNINIT;
        }
        if (len < LIUQIN_USBC_GLINK_HDR_SIZE) {
            return LIUQIN_USB_ERR_TRUNCATED;
        }

        const uint32_t owner = readLe32(frame + 0u);
        const uint32_t rawOp = readLe32(frame + 8u);
        const uint32_t opLow = rawOp & 0xffu;

        // Route USBC_PAN (32780) or legacy SC8180X altmode notify to the ALTMODE codec.
        if (owner == LIUQIN_USBC_GLINK_OWNER_USBC_PAN ||
            (owner == LIUQIN_USBC_GLINK_OWNER_USBC &&
             (opLow == LIUQIN_ALTMODE_OP_WRITE_REQ || opLow == LIUQIN_ALTMODE_OP_NOTIFY_IND))) {
            LiuqinAltmodeEvent evt{};
            const int rc = liuqin_altmode_parse_frame(frame, len, &dpConnectedLatched, &evt);
            if (rc != LIUQIN_USB_OK) {
                return rc;
            }
            altmodeFrames++;
            lastAltmode = evt;
            if (evt.kind == LIUQIN_ALTMODE_EVT_NOTIFY) {
                if (evt.orientation == LIUQIN_TYPEC_ORIENTATION_NONE &&
                    (!evt.is_dp || evt.safe_mode)) {
                    return liuqin_usbdp_seq_disconnect(&seq);
                }
                const LiuqinUsbDataRole role =
                    hasUcsiStatus ? lastUcsiStatus.effective_data_role : seq.usb_role;
                return liuqin_usbdp_seq_handle_altmode(&seq, &evt, role);
            }
            return LIUQIN_USB_OK;
        }

        if (owner == LIUQIN_USBC_GLINK_OWNER_USBC) {
            LiuqinUcsiEvent uevt{};
            const int rc = liuqin_ucsi_parse_frame(frame, len, &uevt);
            if (rc != LIUQIN_USB_OK) {
                return rc;
            }
            ucsiFrames++;

            // If READ_BUF contains a GET_CONNECTOR_STATUS payload (command 0x12), update USB role.
            const uint8_t cmdId = static_cast<uint8_t>(uevt.buf.control & 0xffu);
            if (uevt.kind == LIUQIN_UCSI_EVT_READ_RESP &&
                cmdId == LIUQIN_UCSI_CMD_GET_CON_STATUS &&
                uevt.buf.cci.command_complete && !uevt.buf.cci.error) {
                LiuqinUcsiConnectorStatus cst{};
                const int drc = liuqin_ucsi_decode_connector_status(
                    uevt.buf.message_in, seq.default_role_host, &cst);
                if (drc != LIUQIN_USB_OK) {
                    return drc;
                }
                lastUcsiStatus = cst;
                hasUcsiStatus = true;

                if (!cst.connected) {
                    dpConnectedLatched = false;
                    return liuqin_usbdp_seq_disconnect(&seq);
                }

                const LiuqinAltmodeEvent *altPtr =
                    (lastAltmode.kind == LIUQIN_ALTMODE_EVT_NOTIFY) ? &lastAltmode : nullptr;
                const LiuqinUsbCTopology topo = liuqin_usbc_resolve_topology(altPtr, &cst);
                return liuqin_usbdp_seq_apply(&seq, topo, seq.orientation,
                                              cst.effective_data_role, seq.hpd_high);
            }
            return LIUQIN_USB_OK;
        }

        return LIUQIN_USB_ERR_BAD_OWNER;
    }

    int configureDpMode(const LiuqinDpVideoMode *mode,
                        uint8_t sinkMaxLanes,
                        LiuqinDpLinkRate sinkMaxRate,
                        LiuqinDpLinkConfig *outCfg)
    {
        return liuqin_usbdp_seq_configure_dp_mode(&seq, mode, sinkMaxLanes, sinkMaxRate, outCfg);
    }

    int disconnect()
    {
        dpConnectedLatched = false;
        hasUcsiStatus = false;
        memset(&lastUcsiStatus, 0, sizeof(lastUcsiStatus));
        memset(&lastAltmode, 0, sizeof(lastAltmode));
        return liuqin_usbdp_seq_disconnect(&seq);
    }

    void snapshot(LiuqinUsbDpSnapshot *out) const
    {
        if (!out) {
            return;
        }
        memset(out, 0, sizeof(*out));
        out->initialized = seq.initialized;
        out->has_i2c5 = seq.has_i2c5;
        out->topology = seq.topology;
        out->orientation = seq.orientation;
        out->usb_role = seq.usb_role;
        out->dp_pin = seq.dp_pin;
        out->usb3_lanes = seq.usb3_lanes;
        out->dp_lanes = seq.dp_lanes;
        out->hpd_high = seq.hpd_high;
        out->dp_phy_powered = seq.dp_phy_powered;
        out->dp_mainlink_active = seq.dp_mainlink_active;
        out->dp_link_rate_khz = static_cast<uint32_t>(seq.active_dp_link.link_rate);
        out->dp_active_lanes = seq.active_dp_link.lane_count;
        out->fsa4480_device_id = seq.fsa4480.device_id;
        out->fsa4480_switch_enable = seq.fsa4480.cur_enable;
        out->fsa4480_switch_select = seq.fsa4480.cur_select;
        out->eusb2_revision_id = seq.eusb2.revision_id;
        out->glink_altmode_frames = altmodeFrames;
        out->glink_ucsi_frames = ucsiFrames;
        out->teardown_count = seq.teardown_count;
        out->reconfig_count = seq.reconfig_count;
        out->role_switch_count = seq.role_switch_count;
    }
};

#ifdef KERNEL

const char *topologyName(LiuqinUsbCTopology topo)
{
    switch (topo) {
    case LIUQIN_USBC_TOPO_DISCONNECTED:    return "disconnected";
    case LIUQIN_USBC_TOPO_USB_ONLY:        return "usb3-4lane";
    case LIUQIN_USBC_TOPO_COMBO_PIN_D:     return "combo-pin-d-2usb3-2dp";
    case LIUQIN_USBC_TOPO_DP_4LANE:        return "dp-4lane";
    case LIUQIN_USBC_TOPO_AUDIO_ACCESSORY: return "audio-accessory";
    default:                               return "unknown";
    }
}

const char *orientationName(LiuqinTypeCOrientation orient)
{
    switch (orient) {
    case LIUQIN_TYPEC_ORIENTATION_NORMAL:  return "normal";
    case LIUQIN_TYPEC_ORIENTATION_REVERSE: return "reverse";
    case LIUQIN_TYPEC_ORIENTATION_NONE:
    default:                               return "none";
    }
}

const char *roleName(LiuqinUsbDataRole role)
{
    switch (role) {
    case LIUQIN_USB_ROLE_HOST:   return "host";
    case LIUQIN_USB_ROLE_DEVICE: return "device";
    case LIUQIN_USB_ROLE_NONE:
    default:                     return "none";
    }
}

struct KernelMmioRegion {
    IOMemoryMap *map = nullptr;
    uintptr_t va = 0u;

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

IOLock *gUsbDpLock = nullptr;

IOLock *usbDpLock()
{
    IOLock *l = __atomic_load_n(&gUsbDpLock, __ATOMIC_ACQUIRE);
    if (l) {
        return l;
    }
    IOLock *cand = IOLockAlloc();
    if (!cand) {
        return nullptr;
    }
    if (!__atomic_compare_exchange_n(&gUsbDpLock, &l, cand, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        IOLockFree(cand);
        return l;
    }
    return cand;
}

class ScopedUsbDpLock {
    IOLock *lock_;
public:
    explicit ScopedUsbDpLock(IOLock *l) : lock_(l)
    {
        if (lock_) {
            IOLockLock(lock_);
        }
    }
    ~ScopedUsbDpLock()
    {
        if (lock_) {
            IOLockUnlock(lock_);
        }
    }
};

#endif // KERNEL

} // namespace

#ifdef KERNEL

// File-scope IOService subclass required by XNU OSDeclareDefaultStructors / PAC metaclass ABI.
class LiuqinUsbDpService : public IOService {
    OSDeclareDefaultStructors(LiuqinUsbDpService)

    KernelMmioRegion i2c5Mmio_{};
    KernelMmioRegion dwc3Mmio_{};
    KernelMmioRegion qscratchMmio_{};
    KernelMmioRegion qmpMmio_{};
    KernelMmioRegion dpMmio_{};
    LiuqinUsbDpController ctrl_{};
    bool mmioMapped_ = false;

    void setU32Prop(const char *key, uint32_t value)
    {
        setProperty(key, static_cast<unsigned long long>(value), 32u);
    }

    void setU64Prop(const char *key, uint64_t value)
    {
        setProperty(key, static_cast<unsigned long long>(value), 64u);
    }

public:
    bool configureHardware(bool defaultRoleHost)
    {
        const bool i2cOk = i2c5Mmio_.mapRange(LIUQIN_I2C5_BASE, LIUQIN_I2C5_SIZE);
        const bool dwc3Ok = dwc3Mmio_.mapRange(LIUQIN_USB1_DWC3_BASE, LIUQIN_USB1_DWC3_SIZE);
        const bool qscOk = qscratchMmio_.mapRange(LIUQIN_USB1_QSCRATCH_BASE, LIUQIN_USB1_QSCRATCH_SIZE);
        const bool qmpOk = qmpMmio_.mapRange(LIUQIN_USB1_QMPPHY_BASE, LIUQIN_USB1_QMPPHY_SIZE);
        const bool dpOk = dpMmio_.mapRange(LIUQIN_MDSS_DP0_BASE, LIUQIN_MDSS_DP0_SIZE);
        mmioMapped_ = dwc3Ok && qscOk && qmpOk && dpOk;

        const GeniIo i2c5Io = {
            kernelMmioRead32, kernelMmioWrite32, reinterpret_cast<void *>(i2c5Mmio_.va)
        };
        const LiuqinUsbMmioIo dwc3Io = {
            kernelMmioRead32, kernelMmioWrite32, reinterpret_cast<void *>(dwc3Mmio_.va)
        };
        const LiuqinUsbMmioIo qscIo = {
            kernelMmioRead32, kernelMmioWrite32, reinterpret_cast<void *>(qscratchMmio_.va)
        };
        const LiuqinUsbMmioIo qmpIo = {
            kernelMmioRead32, kernelMmioWrite32, reinterpret_cast<void *>(qmpMmio_.va)
        };
        const LiuqinUsbMmioIo dpIo = {
            kernelMmioRead32, kernelMmioWrite32, reinterpret_cast<void *>(dpMmio_.va)
        };

        // Initialize sequencer; if cold i2c5 is not yet clocked by bootloader, fall back
        // gracefully to policy/MMIO mode without failing boot.
        int rc = ctrl_.init(i2cOk ? &i2c5Io : nullptr,
                            dwc3Ok ? &dwc3Io : nullptr,
                            qscOk ? &qscIo : nullptr,
                            qmpOk ? &qmpIo : nullptr,
                            dpOk ? &dpIo : nullptr,
                            false,
                            defaultRoleHost,
                            kernelDelayUs,
                            nullptr);
        if (rc != LIUQIN_USB_OK && i2cOk) {
            rc = ctrl_.init(nullptr,
                            dwc3Ok ? &dwc3Io : nullptr,
                            qscOk ? &qscIo : nullptr,
                            qmpOk ? &qmpIo : nullptr,
                            dpOk ? &dpIo : nullptr,
                            false,
                            defaultRoleHost,
                            kernelDelayUs,
                            nullptr);
        }

        setName("liuqin-usb-dp");
        setProperty("compatible", "xiaomi,liuqin-sm8475-usb-dp");
        setU64Prop("dwc3-base", LIUQIN_USB1_DWC3_BASE);
        setU64Prop("qscratch-base", LIUQIN_USB1_QSCRATCH_BASE);
        setU64Prop("qmp-phy-base", LIUQIN_USB1_QMPPHY_BASE);
        setU64Prop("qmp-usb3-serdes-base", LIUQIN_QMP_USB3_SERDES_BASE);
        setU64Prop("mdss-dp0-base", LIUQIN_MDSS_DP0_BASE);
        setU64Prop("i2c5-base", LIUQIN_I2C5_BASE);
        setU32Prop("fsa4480-addr", LIUQIN_FSA4480_I2C_ADDR);
        setU32Prop("eusb2-addr", LIUQIN_NXP_EUSB2_I2C_ADDR);
        setProperty("mmio-mapped", mmioMapped_ ? kOSBooleanTrue : kOSBooleanFalse);
        publishTelemetry();
        return rc == LIUQIN_USB_OK;
    }

    void publishTelemetry()
    {
        LiuqinUsbDpSnapshot snap{};
        ctrl_.snapshot(&snap);
        setProperty("Topology", topologyName(snap.topology));
        setProperty("Orientation", orientationName(snap.orientation));
        setProperty("UsbRole", roleName(snap.usb_role));
        setU32Prop("Usb3Lanes", snap.usb3_lanes);
        setU32Prop("DpLanes", snap.dp_lanes);
        setProperty("DpHpdHigh", snap.hpd_high ? kOSBooleanTrue : kOSBooleanFalse);
        setProperty("DpMainlinkActive", snap.dp_mainlink_active ? kOSBooleanTrue : kOSBooleanFalse);
        setU32Prop("DpLinkRateKhz", snap.dp_link_rate_khz);
        setU32Prop("DpActiveLanes", snap.dp_active_lanes);
        setU32Prop("Fsa4480DeviceId", snap.fsa4480_device_id);
        setU32Prop("Eusb2RevisionId", snap.eusb2_revision_id);
        setU32Prop("TeardownCount", snap.teardown_count);
        setU32Prop("ReconfigCount", snap.reconfig_count);
        setU32Prop("RoleSwitchCount", snap.role_switch_count);
    }

    LiuqinUsbDpController &controller() { return ctrl_; }
    const LiuqinUsbDpController &controller() const { return ctrl_; }

    IOReturn setProperties(OSObject *properties) override
    {
        OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
        if (!dict) {
            return kIOReturnBadArgument;
        }
        IOLock *lock = usbDpLock();
        if (!lock) {
            return kIOReturnNotReady;
        }
        ScopedUsbDpLock guard(lock);

        if (OSBoolean *disc = OSDynamicCast(OSBoolean, dict->getObject("disconnect"))) {
            if (disc->getValue()) {
                (void)ctrl_.disconnect();
                publishTelemetry();
                return kIOReturnSuccess;
            }
        }
        if (OSNumber *roleNum = OSDynamicCast(OSNumber, dict->getObject("usb-role"))) {
            const uint32_t rawRole = roleNum->unsigned32BitValue();
            if (rawRole > static_cast<uint32_t>(LIUQIN_USB_ROLE_DEVICE)) {
                return kIOReturnBadArgument;
            }
            const int rc = liuqin_usbdp_seq_apply(
                &ctrl_.seq,
                (ctrl_.seq.topology == LIUQIN_USBC_TOPO_DISCONNECTED)
                    ? LIUQIN_USBC_TOPO_USB_ONLY
                    : ctrl_.seq.topology,
                ctrl_.seq.orientation,
                static_cast<LiuqinUsbDataRole>(rawRole),
                ctrl_.seq.hpd_high);
            if (rc != LIUQIN_USB_OK) {
                return kIOReturnUnsupported;
            }
            publishTelemetry();
            return kIOReturnSuccess;
        }
        return kIOReturnUnsupported;
    }

    void free() override
    {
        dpMmio_.unmap();
        qmpMmio_.unmap();
        qscratchMmio_.unmap();
        dwc3Mmio_.unmap();
        i2c5Mmio_.unmap();
        IOService::free();
    }
};

OSDefineMetaClassAndStructors(LiuqinUsbDpService, IOService)

namespace {
LiuqinUsbDpService *gUsbDpService = nullptr;
} // namespace

extern "C" int liuqin_usb_dp_start(bool default_role_host)
{
    IOLock *lock = usbDpLock();
    if (!lock) {
        return ENOMEM;
    }
    ScopedUsbDpLock guard(lock);

    uint32_t bootDefaultHost = default_role_host ? 1u : 0u;
    if (PE_parse_boot_argn("liuqin-usb-default-host", &bootDefaultHost, sizeof(bootDefaultHost))) {
        default_role_host = (bootDefaultHost != 0u);
    }

    if (gUsbDpService != nullptr) {
        gUsbDpService->publishTelemetry();
        return 0;
    }

    LiuqinUsbDpService *svc = OSTypeAlloc(LiuqinUsbDpService);
    if (!svc || !svc->init()) {
        OSSafeReleaseNULL(svc);
        return ENOMEM;
    }
    (void)svc->configureHardware(default_role_host);

    if (IOService *platform = IOService::getPlatform()) {
        if (svc->attach(platform)) {
            svc->registerService();
        }
    }
    gUsbDpService = svc;

    printf("LQ103 USB_DP ready dwc3=0x%x qmp=0x%x dp=0x%x i2c5=0x%x default-host=%u\n",
           static_cast<unsigned>(LIUQIN_USB1_DWC3_BASE),
           static_cast<unsigned>(LIUQIN_USB1_QMPPHY_BASE),
           static_cast<unsigned>(LIUQIN_MDSS_DP0_BASE),
           static_cast<unsigned>(LIUQIN_I2C5_BASE),
           default_role_host ? 1u : 0u);
    return 0;
}

extern "C" int liuqin_usb_dp_feed_glink(const uint8_t *frame, size_t len)
{
    IOLock *lock = usbDpLock();
    if (!lock) {
        return LIUQIN_USB_ERR_UNINIT;
    }
    ScopedUsbDpLock guard(lock);
    if (!gUsbDpService) {
        return LIUQIN_USB_ERR_UNINIT;
    }
    const int rc = gUsbDpService->controller().feedGlinkFrame(frame, len);
    if (rc == LIUQIN_USB_OK) {
        gUsbDpService->publishTelemetry();
    }
    return rc;
}

extern "C" int liuqin_usb_dp_set_dp_mode(const LiuqinDpVideoMode *mode,
                                         uint8_t sink_max_lanes,
                                         LiuqinDpLinkRate sink_max_rate,
                                         LiuqinDpLinkConfig *out_cfg)
{
    IOLock *lock = usbDpLock();
    if (!lock) {
        return LIUQIN_USB_ERR_UNINIT;
    }
    ScopedUsbDpLock guard(lock);
    if (!gUsbDpService) {
        return LIUQIN_USB_ERR_UNINIT;
    }
    const int rc = gUsbDpService->controller().configureDpMode(mode, sink_max_lanes,
                                                               sink_max_rate, out_cfg);
    if (rc == LIUQIN_USB_OK) {
        gUsbDpService->publishTelemetry();
    }
    return rc;
}

extern "C" int liuqin_usb_dp_disconnect(void)
{
    IOLock *lock = usbDpLock();
    if (!lock) {
        return LIUQIN_USB_ERR_UNINIT;
    }
    ScopedUsbDpLock guard(lock);
    if (!gUsbDpService) {
        return LIUQIN_USB_ERR_UNINIT;
    }
    const int rc = gUsbDpService->controller().disconnect();
    gUsbDpService->publishTelemetry();
    return rc;
}

extern "C" int liuqin_usb_dp_snapshot(LiuqinUsbDpSnapshot *out)
{
    if (!out) {
        return LIUQIN_USB_ERR_NULL;
    }
    IOLock *lock = usbDpLock();
    if (!lock) {
        return LIUQIN_USB_ERR_UNINIT;
    }
    ScopedUsbDpLock guard(lock);
    if (!gUsbDpService) {
        return LIUQIN_USB_ERR_UNINIT;
    }
    gUsbDpService->controller().snapshot(out);
    return LIUQIN_USB_OK;
}

#else // !KERNEL: host-testable C++17 driver shell

namespace {
LiuqinUsbDpController gHostCtrl{};
} // namespace

extern "C" int liuqin_usb_dp_host_init(const GeniIo *i2c5_io,
                                       const LiuqinUsbMmioIo *dwc3_io,
                                       const LiuqinUsbMmioIo *qscratch_io,
                                       const LiuqinUsbMmioIo *qmp_io,
                                       const LiuqinUsbMmioIo *dp_io,
                                       bool swap_sbu_lanes,
                                       bool default_role_host,
                                       LiuqinUsbDelayUsFn delay_us,
                                       void *delay_ctx)
{
    return gHostCtrl.init(i2c5_io, dwc3_io, qscratch_io, qmp_io, dp_io,
                          swap_sbu_lanes, default_role_host, delay_us, delay_ctx);
}

extern "C" int liuqin_usb_dp_start(bool default_role_host)
{
    return gHostCtrl.init(nullptr, nullptr, nullptr, nullptr, nullptr,
                          false, default_role_host, nullptr, nullptr);
}

extern "C" int liuqin_usb_dp_feed_glink(const uint8_t *frame, size_t len)
{
    return gHostCtrl.feedGlinkFrame(frame, len);
}

extern "C" int liuqin_usb_dp_set_dp_mode(const LiuqinDpVideoMode *mode,
                                         uint8_t sink_max_lanes,
                                         LiuqinDpLinkRate sink_max_rate,
                                         LiuqinDpLinkConfig *out_cfg)
{
    return gHostCtrl.configureDpMode(mode, sink_max_lanes, sink_max_rate, out_cfg);
}

extern "C" int liuqin_usb_dp_disconnect(void)
{
    return gHostCtrl.disconnect();
}

extern "C" int liuqin_usb_dp_snapshot(LiuqinUsbDpSnapshot *out)
{
    if (!out) {
        return LIUQIN_USB_ERR_NULL;
    }
    if (!gHostCtrl.seq.initialized) {
        return LIUQIN_USB_ERR_UNINIT;
    }
    gHostCtrl.snapshot(out);
    return LIUQIN_USB_OK;
}

#endif // KERNEL
