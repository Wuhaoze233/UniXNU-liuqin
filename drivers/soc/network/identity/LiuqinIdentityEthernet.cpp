// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native macOS 27.3 (26C5035r) Wi-Fi/Ethernet controller (en0) for Xiaomi Pad 6 Pro (liuqin).
// Publishes IOClassNameOverride="IO80211Controller", IFNET_SUBFAMILY_WIFI, and IOInterfaceName
// so SystemConfiguration, CoreWiFi, airportd, and System Settings classify en0 as native Wi-Fi,
// while keeping TimeSync/WindowServer unblocked before WCN6855 radio firmware finishes loading.
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/OSKextLib.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#define __PRIVATE_SPI__
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IOEthernetInterface.h>
#include <IOKit/network/IONetworkMedium.h>
#include <IOKit/network/IOOutputQueue.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void liuqin_identity_static_init(void) __asm__("__GLOBAL__sub_I_LiuqinIdentityEthernet.cpp");

#define LIUQIN_SIOCSA80211 0x802869c8UL
#define LIUQIN_SIOCGA80211 0xc02869c9UL

namespace {

static constexpr UInt8 kDefaultMac[6] = { 0x02, 0x4c, 0x51, 0x10, 0x00, 0x01 };
int (*volatile gWifiOutput)(mbuf_t) = nullptr;
int (*volatile gWifiRequest)(unsigned long, void *) = nullptr;
int (*volatile gWifiKernelRequest)(unsigned long, void *, void *, uint32_t) = nullptr;
volatile bool gWifiLink = false;
volatile uint64_t gWifiSpeedBps = 0;

} // namespace

class LiuqinWifiInterface : public IOEthernetInterface {
    OSDeclareDefaultStructors(LiuqinWifiInterface)
public:
    SInt32 performCommand(IONetworkController *controller, unsigned long cmd, void *arg0, void *arg1) override {
        if (cmd == LIUQIN_SIOCSA80211 || cmd == LIUQIN_SIOCGA80211) {
            int (*request)(unsigned long, void *) = __atomic_load_n(&gWifiRequest, __ATOMIC_ACQUIRE);
            if (!request || !arg1) return ENXIO;
            return request(cmd, arg1);
        }
        return IOEthernetInterface::performCommand(controller, cmd, arg0, arg1);
    }

    IOReturn attachToDataLinkLayer(IOOptionBits options, void *parameter) override {
        setInterfaceSubType(IFNET_SUBFAMILY_WIFI);
        const IOReturn result = IOEthernetInterface::attachToDataLinkLayer(options, parameter);
        if (result == kIOReturnSuccess) {
            char name[16];
            snprintf(name, sizeof name, "%s%u", getNamePrefix(), getUnitNumber());
            setProperty("IOInterfaceName", name);
        }
        return result;
    }
};
OSDefineMetaClassAndStructors(LiuqinWifiInterface, IOEthernetInterface)

class LiuqinIdentityEthernet : public IOEthernetController {
    OSDeclareDefaultStructors(LiuqinIdentityEthernet)
    IOEthernetInterface *interface = nullptr;
    const IONetworkMedium *medium = nullptr;
    bool enabled = false;
public:
    bool start(IOService *provider) override {
        if (!IOEthernetController::start(provider)) return false;
        OSDictionary *dict = OSDictionary::withCapacity(1);
        IONetworkMedium *m = IONetworkMedium::medium(kIOMediumEthernetAuto, 0);
        bool ok = dict && m && IONetworkMedium::addMedium(dict, m) && publishMediumDictionary(dict);
        if (ok) medium = m;
        OSSafeReleaseNULL(dict);
        if (ok) ok = setProperty("IOBuiltin", kOSBooleanTrue);
        if (ok) ok = setProperty("IOClassNameOverride", "IO80211Controller");
        if (ok) {
            setLinkStatus(kIONetworkLinkValid, nullptr);
            ok = attachInterface(reinterpret_cast<IONetworkInterface **>(&interface), true);
        }
        if (!ok) {
            if (interface) { detachInterface(interface); OSSafeReleaseNULL(interface); }
            OSSafeReleaseNULL(medium);
            IOEthernetController::stop(provider);
        }
        return ok;
    }

    void stop(IOService *provider) override {
        if (interface) { detachInterface(interface); OSSafeReleaseNULL(interface); }
        OSSafeReleaseNULL(medium);
        IOEthernetController::stop(provider);
    }

    IONetworkInterface *createInterface() override {
        LiuqinWifiInterface *made = OSTypeAlloc(LiuqinWifiInterface);
        if (made && !made->init(this)) OSSafeReleaseNULL(made);
        return made;
    }

    bool configureInterface(IONetworkInterface *netif) override {
        if (!IOEthernetController::configureInterface(netif)) return false;
        OSData *mac = OSData::withBytes(kDefaultMac, sizeof kDefaultMac);
        bool ok = mac && netif->setProperty("IOBuiltin", kOSBooleanTrue) && netif->setProperty("IOMACAddress", mac);
        OSSafeReleaseNULL(mac);
        return ok;
    }

    UInt32 getFeatures() const override { return kIONetworkFeatureNoBSDWait; }

    IOReturn getHardwareAddress(IOEthernetAddress *out) override {
        if (!out) return kIOReturnBadArgument;
        memcpy(out->bytes, kDefaultMac, sizeof kDefaultMac);
        return kIOReturnSuccess;
    }

    IOReturn getChecksumSupport(UInt32 *checksumMask, UInt32 checksumFamily, bool isOutput) override {
        if (!checksumMask) return kIOReturnBadArgument;
        *checksumMask = 0;
        if (checksumFamily != kChecksumFamilyTCPIP) return kIOReturnUnsupported;
        uint32_t hwCsum = 1;
        PE_parse_boot_argn("wifi-hw-csum", &hwCsum, sizeof hwCsum);
        if (!hwCsum) return kIOReturnUnsupported;
        *checksumMask = isOutput
            ? static_cast<UInt32>(kChecksumTCP | kChecksumUDP | kChecksumTCPIPv6 | kChecksumUDPIPv6)
            : static_cast<UInt32>(kChecksumIP | kChecksumTCP | kChecksumUDP | kChecksumTCPIPv6 | kChecksumUDPIPv6);
        return kIOReturnSuccess;
    }

    void updateLink(bool up, uint64_t speedBps) {
        if (!enabled) {
            setLinkStatus(kIONetworkLinkValid, nullptr);
            return;
        }
        setLinkStatus(kIONetworkLinkValid | (up ? kIONetworkLinkActive : 0),
                      up ? medium : nullptr, up ? speedBps : 0);
    }

    IOReturn enable(IONetworkInterface *) override {
        enabled = true;
        const bool up = __atomic_load_n(&gWifiOutput, __ATOMIC_ACQUIRE) != nullptr &&
                        __atomic_load_n(&gWifiLink, __ATOMIC_ACQUIRE);
        updateLink(up, __atomic_load_n(&gWifiSpeedBps, __ATOMIC_ACQUIRE));
        return kIOReturnSuccess;
    }

    IOReturn disable(IONetworkInterface *) override {
        enabled = false;
        setLinkStatus(kIONetworkLinkValid, nullptr);
        return kIOReturnSuccess;
    }

    UInt32 outputPacket(mbuf_t packet, void *) override {
        if (!packet) return kIOReturnOutputDropped;
        int (*outFn)(mbuf_t) = __atomic_load_n(&gWifiOutput, __ATOMIC_ACQUIRE);
        if (!outFn) {
            freePacket(packet);
            return kIOReturnOutputDropped;
        }
        return outFn(packet) == 0 ? kIOReturnOutputSuccess : kIOReturnOutputDropped;
    }

    IOReturn setPromiscuousMode(bool) override { return kIOReturnSuccess; }
    IOReturn setMulticastMode(bool) override { return kIOReturnSuccess; }
    IOReturn setMulticastList(IOEthernetAddress *list, UInt32 count) override {
        return (count && !list) ? kIOReturnBadArgument : kIOReturnSuccess;
    }

    IOEthernetInterface *getIdentityInterface() const { return interface; }
};
OSDefineMetaClassAndStructors(LiuqinIdentityEthernet, IOEthernetController)
static_assert(sizeof(IOEthernetController) == 0x118, "Pinned parent extent");

namespace {
LiuqinIdentityEthernet *volatile liveController = nullptr;

void worker(void *, wait_result_t) {
    const char *stage = "bsd";
    IOReturn status = kIOReturnError;
    LiuqinIdentityEthernet *controller = nullptr;
    IOService *parent = nullptr;
    bool attached = false, started = false;
    mach_timespec_t timeout = { 30, 0 };
    IOService *bsd = IOService::waitForService(IOService::resourceMatching("IOBSD"), &timeout);
    if (!bsd) goto done;
    {
        stage = "family";
        OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.iokit.IONetworkingFamily");
        const OSSymbol *symbol = OSSymbol::withCString("IOEthernetController");
        const OSMetaClass *mc = symbol ? OSMetaClass::getMetaClassWithName(symbol) : nullptr;
        OSSafeReleaseNULL(symbol);
        IOLog("LQ107 ETHERNET: stage=family rc=%x parent_bytes=%u\n", loaded, mc ? mc->getClassSize() : 0);
        if ((loaded != kOSReturnSuccess && loaded != kOSKextReturnStartStopError) || !mc || mc->getClassSize() != 0x118) goto done;
        stage = "prequiet";
        IOService *platform = IOService::getPlatform();
        status = platform ? platform->waitQuiet(30ULL * 1000000000ULL) : kIOReturnNotReady;
        IOLog("LQ107 ETHERNET: stage=prequiet rc=%x\n", status);
        if (status != kIOReturnSuccess) goto done;
        stage = "constructors";
        void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (!handle) goto done;
        liuqin_identity_static_init();
        status = OSMetaClass::postModLoad(handle);
        if (status != kIOReturnSuccess) goto done;
        stage = "init";
        controller = OSTypeAlloc(LiuqinIdentityEthernet);
        parent = IOService::getResourceService();
        if (!controller || !parent || !controller->init(nullptr)) goto done;
        stage = "attach";
        attached = controller->attach(parent);
        if (!attached) goto done;
        stage = "start";
        started = controller->start(parent);
        if (!started) goto done;
        controller->registerService();
        stage = "native-name";
        IOEthernetInterface *netif = controller->getIdentityInterface();
        bool ready = false;
        for (unsigned i = 0; netif && i < 300; ++i) {
            OSObject *name = netif->copyProperty("BSD Name");
            ready = OSDynamicCast(OSString, name) && netif->getIfnet() != nullptr &&
                    (netif->getInterfaceState() & kIONetworkInterfaceRegisteredState) != 0;
            OSSafeReleaseNULL(name);
            if (ready) break;
            IOSleep(100);
        }
        if (!ready) goto done;
        stage = "postquiet";
        status = platform->waitQuiet(30ULL * 1000000000ULL);
        IOLog("LQ107 ETHERNET: stage=postquiet rc=%x\n", status);
        if (status != kIOReturnSuccess) goto done;
        OSObject *name = netif->copyProperty("BSD Name");
        OSData *mac = OSDynamicCast(OSData, netif->getProperty("IOMACAddress"));
        IOLog("LQ107 ETHERNET: stage=ready cls=%s bsd=%s unit=%u builtin=%u wifi=1 mac_bytes=%u\n",
              netif->getMetaClass()->getClassName(),
              OSDynamicCast(OSString, name) ? static_cast<OSString *>(name)->getCStringNoCopy() : "unknown",
              netif->getUnitNumber(),
              netif->getProperty("IOBuiltin") == kOSBooleanTrue,
              mac ? mac->getLength() : 0);
        OSSafeReleaseNULL(name);
        __atomic_store_n(&liveController, controller, __ATOMIC_RELEASE);
        controller = nullptr;
        stage = "complete";
        status = kIOReturnSuccess;
    }
done:
    if (!__atomic_load_n(&liveController, __ATOMIC_ACQUIRE) && status == kIOReturnSuccess) status = kIOReturnError;
    if (controller) {
        if (started) controller->stop(parent);
        if (attached) controller->detach(parent);
        controller->release();
    }
    IOLog("LQ107 ETHERNET: stage=%s rc=%x retained=%u\n",
          stage, status, __atomic_load_n(&liveController, __ATOMIC_ACQUIRE) != nullptr);
    thread_terminate(current_thread());
}
} // namespace

extern "C" bool sheng_ethernet_wifi_attach(
    int (*output)(mbuf_t),
    int (*request)(unsigned long, void *),
    int (*kernelRequest)(unsigned long, void *, void *, uint32_t)
) {
    LiuqinIdentityEthernet *ctrl = __atomic_load_n(&liveController, __ATOMIC_ACQUIRE);
    if (!ctrl || !ctrl->getIdentityInterface() || !ctrl->getIdentityInterface()->getIfnet()) return false;
    __atomic_store_n(&gWifiRequest, request, __ATOMIC_RELEASE);
    __atomic_store_n(&gWifiKernelRequest, kernelRequest, __ATOMIC_RELEASE);
    __atomic_store_n(&gWifiOutput, output, __ATOMIC_RELEASE);
    return true;
}

extern "C" void sheng_ethernet_wifi_link(bool up) {
    __atomic_store_n(&gWifiLink, up, __ATOMIC_RELEASE);
    LiuqinIdentityEthernet *ctrl = __atomic_load_n(&liveController, __ATOMIC_ACQUIRE);
    if (ctrl) ctrl->updateLink(up, __atomic_load_n(&gWifiSpeedBps, __ATOMIC_ACQUIRE));
}

extern "C" void sheng_ethernet_wifi_speed(uint64_t bps) {
    __atomic_store_n(&gWifiSpeedBps, bps, __ATOMIC_RELEASE);
    LiuqinIdentityEthernet *ctrl = __atomic_load_n(&liveController, __ATOMIC_ACQUIRE);
    if (ctrl && __atomic_load_n(&gWifiLink, __ATOMIC_ACQUIRE)) ctrl->updateLink(true, bps);
}

extern "C" ifnet_t sheng_ethernet_ifnet(void) {
    LiuqinIdentityEthernet *ctrl = __atomic_load_n(&liveController, __ATOMIC_ACQUIRE);
    return (ctrl && ctrl->getIdentityInterface()) ? ctrl->getIdentityInterface()->getIfnet() : nullptr;
}

extern "C" void liuqin_identity_ethernet_start(void) {
    thread_t thread = nullptr;
    const kern_return_t rc = kernel_thread_start(worker, nullptr, &thread);
    if (rc == KERN_SUCCESS) thread_deallocate(thread);
    else IOLog("LQ107 ETHERNET: stage=spawn rc=%x\n", rc);
}
