// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native macOS 27.3 (26C5035r) Apple80211 / airportd Wi-Fi network bridge for
// Xiaomi Pad 6 Pro (liuqin, Qualcomm WCN6855 / ath11k via nw_abi.h).
//
// Exposes full SIOCGA80211 / SIOCSA80211 ioctl and kernel-buffer dispatch on en0,
// CoreWiFi / airportd kernel events (kev_post_msg class 6 subclass 1), /dev/bpf RX
// tapping (eliminating macOS IPConfiguration 60 s RouterARPTimedOut stalls), and
// WCN6855 hardware RX/TX checksum offloads.
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <net/bpf.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <net/if_ether.h>
#include <net/kpi_interface.h>
#include <netinet/in.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <sys/errno.h>
#include <sys/kern_event.h>
#include <sys/kpi_mbuf.h>
#include <sys/systm.h>

#include "nw_abi.h"
#include "nw_control_endpoint.h"
#include "WifiLink.h"
#include "WifiScan.h"
#include "WifiScanPolicy.h"
#include "WifiScanResult.h"

extern "C" bool sheng_ethernet_wifi_attach(
    int (*output)(mbuf_t),
    int (*request)(unsigned long, void *),
    int (*kernelRequest)(unsigned long, void *, void *, uint32_t)
);
extern "C" void sheng_ethernet_wifi_link(bool up);
extern "C" void sheng_ethernet_wifi_speed(uint64_t bps);
extern "C" ifnet_t sheng_ethernet_ifnet(void);
extern "C" void native_wifi_logf(int level, const char *fmt, ...);
extern "C" int sheng_wifi_file(const char *name, const uint8_t **data, size_t *size);
extern "C" void sheng_wifi_wake(void);
extern "C" int liuqin_kev_post(struct kev_msg *) __asm__("_kev_post_msg");

#define LIUQIN_SIOCSA80211 0x802869c8UL   // _IOW('i', 200, struct apple80211req)
#define LIUQIN_SIOCGA80211 0xc02869c9UL   // _IOWR('i', 201, struct apple80211req)

namespace {

struct apple80211req {
    char req_if_name[16];
    int32_t req_type;
    int32_t req_val;
    uint32_t req_len;
    uint32_t req_kernel;
    user_addr_t req_data;
};
static_assert(sizeof(apple80211req) == 40 && __builtin_offsetof(apple80211req, req_data) == 32,
              "26C5035r apple80211req wire layout");

// Apple80211 request codes verified on macOS 27.3 (26C5035r).
enum : int32_t {
    kSsid = 1, kAuthType = 2, kCipherKey = 3, kChannel = 4, kPowerSave = 5,
    kTxPower = 7, kRate = 8, kBssid = 9, kScanReq = 10, kScanResult = 11,
    kCardCaps = 12, kState = 13, kPhyMode = 14, kOpMode = 15, kRssi = 16,
    kNoise = 17, kPower = 19, kAssociate = 20, kAssociateResult = 21,
    kDisassociate = 22, kSupportedChannels = 27, kLocale = 28, kDeauth = 29,
    kDriverVersion = 43, kHardwareVersion = 44, kCountryCode = 51,
    kRadioInfo = 54, kMcs = 57, kScanReqMultiple = 86, kScanCacheClear = 90,
    kCurrentNetwork = 103, kChannelsInfo = 207, kHwSupportedChannels = 254,
    kAbortScan = 382, kVirtualIfState = 503, kDeviceTypeInDhcpAllow = 552,
    kProtocolCleanupComplete = 560, kConnectionId = 563,
};

// Apple80211 kernel event codes (class 6, subclass 1).
enum : uint32_t {
    kEvPowerChanged = 1, kEvSsidChanged = 2, kEvBssidChanged = 3,
    kEvLinkChanged = 4, kEvAssocDone = 9, kEvScanDone = 10,
};

// Association result codes expected by CoreWiFi / airportd.
enum : int32_t {
    kAssocPending = 0, kAssocOk = 1, kAssocFailed = 2,
    kAssocTimeout = 9, kAssocBadKey = 21,
};

// 26C5035r apple80211_join_status (548 bytes).
struct assoc_event27 {
    uint8_t attempts[10][52];
    uint32_t reserved[2], reason, result, has_result;
    uint8_t join_addr[6], join_pad[2];
};
static_assert(sizeof(assoc_event27) == 548 &&
              __builtin_offsetof(assoc_event27, result) == 0x214 &&
              __builtin_offsetof(assoc_event27, has_result) == 0x218 &&
              __builtin_offsetof(assoc_event27, join_addr) == 0x21c,
              "26C5035r association event");

// 26C5035r APPLE80211_M_BSSID_CHANGED (28 bytes).
enum : uint32_t { kBssidChangeLinkDown = 2, kBssidChangeLinkUpJoin = 3 };
struct bssid_changed_event {
    uint32_t reserved[6];
    uint32_t reason;
};
static_assert(sizeof(bssid_changed_event) == 28 &&
              __builtin_offsetof(bssid_changed_event, reason) == 0x18,
              "26C5035r bssid changed event");

using channel = liuqin_wifi_channel;
struct channels_list {
    uint32_t version;
    uint32_t count;
    channel list[401];
    uint32_t unused;
};
using scan_result = liuqin_wifi_scan_result;

struct assoc_parameters {
    uint32_t ssid_length;
    uint8_t ssid[32];
    uint8_t bssid[6], unused[2];
    uint32_t key_version, key_length, key_cipher;
    uint16_t key_flags, key_index;
    uint8_t key[64];
};
struct assoc_request {
    uint32_t version;
    uint16_t mode, auth_lower, auth_upper, unused;
    assoc_parameters network;
    uint8_t rest[0x250 - 0x88];
};
struct assoc_request27 {
    uint32_t version;
    uint16_t mode, unused;
    uint32_t auth_lower, auth_upper;
    assoc_parameters network;
    uint8_t rest[0x290 - 0x8c];
};
struct link_event {
    uint8_t down, unused0[3];
    int32_t rssi;
    uint16_t snr, noise;
    uint8_t unused1[4];
    uint8_t involuntary, unused2[3];
    uint32_t reason, subreason;
    uint8_t unused3[4];
};

static_assert(sizeof(scan_result) == LIUQIN_WIFI_SCAN_RESULT_BYTES &&
              __builtin_offsetof(scan_result, ssid_length) == 0x60 &&
              __builtin_offsetof(scan_result, age_ms) == 0x84 &&
              __builtin_offsetof(scan_result, elements) == LIUQIN_WIFI_SCAN_ELEMENTS &&
              __builtin_offsetof(scan_result, timestamp) == LIUQIN_WIFI_SCAN_TIMESTAMP,
              "26C5035r scan result layout");
static_assert(sizeof(assoc_parameters) == 0x7c &&
              __builtin_offsetof(assoc_parameters, key) == 0x3c &&
              __builtin_offsetof(assoc_parameters, key_length) == 0x30 &&
              __builtin_offsetof(assoc_parameters, key_cipher) == 0x34,
              "association network prefix");
static_assert(sizeof(assoc_request) == 592 && __builtin_offsetof(assoc_request, network) == 0x0c,
              "legacy association layout");
static_assert(sizeof(assoc_request27) == 656 && __builtin_offsetof(assoc_request27, network) == 0x10,
              "26C5035r association layout");
static_assert(sizeof(channels_list) == 4824, "channel list layout");
static_assert(sizeof(link_event) == 32, "link event layout");

ifnet_t gIf;
uint8_t gMac[6];
lck_grp_t *gGrp;
lck_mtx_t *gLock;
bool gPower = true;
bool gLinkSuppressed = false;
bool gKeyed = false;
bool gHwCsum = true;
bool gAssocModern = false;
bool gUserJoin = false;
volatile bool gJoinPending = false;
volatile uint32_t gScanning = 0;
volatile uint32_t gPowerSaveMode = 0;
int32_t gAssocResult = kAssocFailed;
uint32_t gConnectionId = 0;
uint32_t gLastCleanedConnectionId = 0;
uint32_t gScanCursor = 0;
uint32_t gResultsShown = 0;
uint32_t gVirtualIfState[5] = {};
uint64_t gLinkUpMs = 0;
uint64_t gLastPsScanMs = 0;
liuqin_wifi_air gAir = {};
thread_call_t gCachedScan = nullptr;

uint32_t gRxFrames, gRxErrors, gTxRefused;
int gRxLastError;
uint32_t gRxNoBuffer, gRxChains, gRxLongest;
mbuf_t gRxHead, gRxTail, gRxSpare;
uint32_t gRxBulkAllocations, gRxAllocRetries;
uint32_t gRxPendingPackets, gRxPendingBytes, gRxBatches, gRxLargestBatch;

uint64_t continuous_ms() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_continuous_time(), &ns);
    return ns / 1000000ULL;
}

void log(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void log(int level, const char *fmt, ...) {
    char line[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    native_wifi_logf(level, "%s", line);
}

void post_event(uint32_t code, const void *payload, size_t length) {
    char name[16] = "en0";
    struct kev_msg msg {};
    msg.vendor_code = KEV_VENDOR_APPLE;
    msg.kev_class = 6;     // KEV_IEEE80211_CLASS
    msg.kev_subclass = 1;  // KEV_IEEE80211_SUBCLASS
    msg.event_code = code;
    msg.dv[0].data_length = sizeof name;
    msg.dv[0].data_ptr = name;
    msg.dv[1].data_length = static_cast<uint32_t>(length);
    msg.dv[1].data_ptr = const_cast<void *>(payload);
    const int error = liuqin_kev_post(&msg);
    if (code != kEvScanDone || error) {
        log(6, "wifi-net: event %u bytes %u -> %d", code, static_cast<unsigned>(length), error);
    }
}

void post_link(bool up) {
    gLinkUpMs = up ? continuous_ms() : 0;
    sheng_ethernet_wifi_link(up);
}

void post_link_down(bool involuntary, int reason) {
    post_link(false);
    memset(&gAir, 0, sizeof gAir);
    gLastPsScanMs = 0;
    link_event ev {};
    ev.down = 1;
    ev.involuntary = involuntary ? 1 : 0;
    ev.reason = static_cast<uint32_t>(reason);
    post_event(kEvLinkChanged, &ev, sizeof ev);
    bssid_changed_event bev {};
    bev.reason = kBssidChangeLinkDown;
    post_event(kEvSsidChanged, nullptr, 0);
    post_event(kEvBssidChanged, &bev, sizeof bev);
}

void post_association_result() {
    if (gAssocModern) {
        assoc_event27 event {};
        event.result = static_cast<uint32_t>(gAssocResult);
        event.has_result = 1;
        nw_wifi_status current {};
        nw_wifi_status_get(&current);
        memcpy(event.attempts[0], current.bssid, 6);
        memcpy(event.join_addr, current.bssid, 6);
        post_event(kEvAssocDone, &event, sizeof event);
    } else {
        post_event(kEvAssocDone, nullptr, 0);
    }
}

void disconnect_user() {
    const bool pending = __atomic_exchange_n(&gJoinPending, false, __ATOMIC_ACQ_REL);
    gUserJoin = true;
    gLinkSuppressed = true;
    gAssocResult = kAssocFailed;
    nw_wifi_disconnect();
    sheng_wifi_wake();
    log(6, "wifi-net: explicit link down");
    post_link_down(false, 0);
    if (pending) post_association_result();
}

int wait_teardown() {
    sheng_wifi_wake();
    for (unsigned waited = 0; waited < 2000; waited += 10) {
        nw_wifi_status current {};
        nw_wifi_status_get(&current);
        if (current.state < NW_STA_AUTH && !nw_wifi_teardown_pending()) {
            gLinkSuppressed = false;
            return 0;
        }
        IOSleep(10);
    }
    log(4, "wifi-net: disconnect did not drain within 2000 ms");
    return ETIMEDOUT;
}

int drain_disconnect() {
    disconnect_user();
    return wait_teardown();
}

void visible_status(nw_wifi_status &st) {
    nw_wifi_status_get(&st);
    if (gPower && gLinkSuppressed && st.state < NW_STA_AUTH && !nw_wifi_teardown_pending()) {
        gLinkSuppressed = false;
    }
    if (!gPower || gLinkSuppressed) {
        st.state = NW_STA_IDLE;
        st.ssid_len = 0;
        memset(st.ssid, 0, sizeof st.ssid);
        memset(st.bssid, 0, sizeof st.bssid);
        st.freq_mhz = 0;
        st.signal_dbm = 0;
    }
}

void on_scan_done() {
    __atomic_store_n(&gScanning, 0u, __ATOMIC_RELEASE);
    gScanCursor = 0;
    post_event(kEvScanDone, nullptr, 0);
    const int n = nw_wifi_bss_count();
    log(6, "wifi-net: scan done (%d APs)", n);
}

void cached_scan_done(thread_call_param_t, thread_call_param_t) {
    on_scan_done();
}

void on_connect_done(int result) {
    if (!gPower || gLinkSuppressed) {
        log(6, "wifi-net: ignore join completion after explicit disconnect: %d", result);
        return;
    }
    nw_wifi_status snapshot {};
    nw_wifi_status_get(&snapshot);
    if (result == NW_RES_OK && snapshot.state != NW_STA_UP) {
        log(6, "wifi-net: ignore authorization without active link");
        return;
    }
    gAssocResult = result == NW_RES_OK ? kAssocOk
                 : result == NW_RES_BAD_KEY ? kAssocBadKey
                 : result == NW_RES_TIMEOUT ? kAssocTimeout
                 : kAssocFailed;
    const bool pending = __atomic_exchange_n(&gJoinPending, false, __ATOMIC_ACQ_REL);
    log(6, "wifi-net: join finished result=%d state=%u freq=%u rssi=%d",
        result, snapshot.state, snapshot.freq_mhz, snapshot.signal_dbm);
    if (result == NW_RES_OK && ++gConnectionId == 0) gConnectionId = 1;
    post_link(result == NW_RES_OK);
    if (pending) post_association_result();
    if (result == NW_RES_OK) {
        if (snapshot.tx_rate_100kbps) {
            sheng_ethernet_wifi_speed(static_cast<uint64_t>(snapshot.tx_rate_100kbps) * 100000ULL);
        }
        bssid_changed_event bev {};
        bev.reason = kBssidChangeLinkUpJoin;
        post_event(kEvSsidChanged, nullptr, 0);
        post_event(kEvBssidChanged, &bev, sizeof bev);
        link_event ev {};
        ev.rssi = snapshot.signal_dbm;
        ev.noise = static_cast<uint16_t>(-95);
        ev.snr = snapshot.signal_dbm > -95 ? static_cast<uint16_t>(snapshot.signal_dbm + 95) : 0;
        post_event(kEvLinkChanged, &ev, sizeof ev);
    }
}

void on_link_lost(int reason) {
    log(6, "wifi-net: link lost reason=%d", reason);
    gAssocResult = kAssocFailed;
    post_link_down(true, reason);
}

void on_link_update(const nw_wifi_status *status) {
    if (!status || !gPower || gLinkSuppressed || status->state != NW_STA_UP) return;
    if (status->tx_rate_100kbps) {
        sheng_ethernet_wifi_speed(static_cast<uint64_t>(status->tx_rate_100kbps) * 100000ULL);
    }
    if (status->signal_dbm >= 0) return;
    link_event ev {};
    ev.rssi = status->signal_dbm;
    ev.noise = static_cast<uint16_t>(-95);
    ev.snr = status->signal_dbm > -95 ? static_cast<uint16_t>(status->signal_dbm + 95) : 0;
    post_event(kEvLinkChanged, &ev, sizeof ev);
}

void release_rx_spares() {
    while (gRxSpare) {
        mbuf_t packet = gRxSpare;
        gRxSpare = mbuf_nextpkt(packet);
        mbuf_setnextpkt(packet, nullptr);
        mbuf_freem(packet);
    }
}

void flush_rx() {
    release_rx_spares();
    if (!gRxHead || !gIf) return;
    mbuf_t packets = gRxHead;
    const uint32_t count = gRxPendingPackets, bytes = gRxPendingBytes;
    gRxHead = gRxTail = nullptr;
    gRxPendingPackets = gRxPendingBytes = 0;
    struct ifnet_stat_increment_param inc {};
    inc.packets_in = count;
    inc.bytes_in = bytes;
    const errno_t error = ifnet_input(gIf, packets, &inc);
    gRxBatches++;
    if (count > gRxLargestBatch) gRxLargestBatch = count;
    if (error) { gRxErrors += count; gRxLastError = error; }
    else gRxFrames += count;
}

mbuf_t allocate_rx(size_t length) {
    if (length <= 2048) {
        if (!gRxSpare) {
            unsigned chunks = 1;
            if (!mbuf_allocpacket_list(16, MBUF_DONTWAIT, 2048, &chunks, &gRxSpare)) gRxBulkAllocations++;
        }
        if (gRxSpare) {
            mbuf_t packet = gRxSpare;
            gRxSpare = mbuf_nextpkt(packet);
            mbuf_setnextpkt(packet, nullptr);
            return packet;
        }
    }
    mbuf_t packet = nullptr;
    if (mbuf_allocpacket(MBUF_DONTWAIT, length, nullptr, &packet)) return nullptr;
    return packet;
}

void apply_rx_csum(mbuf_t m, const uint8_t *frame, size_t held, size_t length, uint32_t csumFlags) {
    if (!gHwCsum || !(csumFlags & NW_CSUM_RX_VALID) || held < 34) return;
    const unsigned ethType = (static_cast<unsigned>(frame[12]) << 8) | frame[13];
    if (ethType == 0x0800u) {
        const uint8_t *ip = frame + 14;
        const unsigned ihl = static_cast<unsigned>(ip[0] & 0x0fu) * 4u;
        const unsigned total = (static_cast<unsigned>(ip[2]) << 8) | ip[3];
        const unsigned frag = ((static_cast<unsigned>(ip[6]) << 8) | ip[7]) & 0x3fffu;
        if ((ip[0] >> 4) != 4u || ihl != 20u || frag != 0u || total < 20u || 14u + total > length) return;
        const uint8_t proto = ip[9];
        if (proto == 6u && total >= 40u) {
            mbuf_set_csum_performed(m, MBUF_CSUM_DID_IP | MBUF_CSUM_IP_GOOD | MBUF_CSUM_DID_DATA | MBUF_CSUM_PSEUDO_HDR, 0xffffu);
        } else if (proto == 17u && total >= 28u && held >= 42u && (frame[40] | frame[41]) != 0u) {
            mbuf_set_csum_performed(m, MBUF_CSUM_DID_IP | MBUF_CSUM_IP_GOOD | MBUF_CSUM_DID_DATA | MBUF_CSUM_PSEUDO_HDR, 0xffffu);
        } else {
            mbuf_set_csum_performed(m, MBUF_CSUM_DID_IP | MBUF_CSUM_IP_GOOD, 0u);
        }
    } else if (ethType == 0x86ddu && held >= 62u) {
        const uint8_t *ip6 = frame + 14;
        const unsigned plen = (static_cast<unsigned>(ip6[4]) << 8) | ip6[5];
        const uint8_t nh = ip6[6];
        if ((ip6[0] >> 4) != 6u || 14u + 40u + plen > length) return;
        if (nh == 6u && plen >= 20u) {
            mbuf_set_csum_performed(m, MBUF_CSUM_DID_DATA | MBUF_CSUM_PSEUDO_HDR, 0xffffu);
        } else if (nh == 17u && plen >= 8u && (frame[60] | frame[61]) != 0u) {
            mbuf_set_csum_performed(m, MBUF_CSUM_DID_DATA | MBUF_CSUM_PSEUDO_HDR, 0xffffu);
        }
    }
}

void on_rx_packet_ex(void *context, size_t length, nw_packet_reader reader, uint32_t csumFlags) {
    if (!gIf) gIf = sheng_ethernet_ifnet();
    if (!gIf || length < 14) return;
    enum : size_t { Align = 2 };
    mbuf_t m = allocate_rx(length + Align);
    if (!m && gRxHead) {
        flush_rx();
        gRxAllocRetries++;
        m = allocate_rx(length + Align);
    }
    if (!m) { gRxNoBuffer++; return; }
    if (length > gRxLongest) gRxLongest = static_cast<uint32_t>(length);
    if (mbuf_next(m)) gRxChains++;
    size_t done = 0;
    bool first = true;
    for (mbuf_t n = m; n; n = mbuf_next(n)) {
        size_t room = mbuf_maxlen(n) - mbuf_leadingspace(n);
        if (first) {
            if (room < Align + 14) break;
            mbuf_setdata(n, static_cast<uint8_t *>(mbuf_datastart(n)) + mbuf_leadingspace(n) + Align, 0);
            room -= Align;
        }
        const size_t take = length - done < room ? length - done : room;
        if (reader(context, done, mbuf_data(n), take)) { done = 0; break; }
        mbuf_setlen(n, take);
        done += take;
        first = false;
    }
    if (done != length) { gRxNoBuffer++; mbuf_freem(m); return; }
    const uint8_t *frame = static_cast<const uint8_t *>(mbuf_data(m));
    const size_t held = mbuf_len(m);
    mbuf_pkthdr_setlen(m, length);
    mbuf_pkthdr_setrcvif(m, gIf);
    apply_rx_csum(m, frame, held, length, csumFlags);
    // Tap inbound frames to /dev/bpf before stripping the 14-byte Ethernet header so macOS
    // IPConfiguration's arp_client_detect() observes router ARP replies immediately.
    bpf_tap_in(gIf, DLT_EN10MB, m, nullptr, 0);
    mbuf_pkthdr_setheader(m, mbuf_data(m));
    mbuf_adj(m, 14);
    mbuf_setnextpkt(m, nullptr);
    if (gRxTail) mbuf_setnextpkt(gRxTail, m); else gRxHead = m;
    gRxTail = m;
    gRxPendingPackets++;
    gRxPendingBytes += static_cast<uint32_t>(length);
    if (gRxPendingPackets >= 128) flush_rx();
}

void on_rx_packet(void *context, size_t length, nw_packet_reader reader) {
    on_rx_packet_ex(context, length, reader, 0u);
}

int flat_read(void *context, size_t offset, void *destination, size_t length) {
    memcpy(destination, static_cast<uint8_t *>(context) + offset, length);
    return 0;
}

void on_rx(const uint8_t *eth, size_t length) {
    on_rx_packet_ex(const_cast<uint8_t *>(eth), length, flat_read, 0u);
}

const struct nw_wifi_events gEvents = {
    on_scan_done, on_connect_done, on_link_lost, on_rx, flush_rx,
    on_rx_packet, on_link_update, on_rx_packet_ex
};

int mbuf_read(void *context, size_t offset, void *destination, size_t length) {
    return mbuf_copydata(static_cast<mbuf_t>(context), offset, length, destination);
}

void mbuf_release(void *context) {
    mbuf_freem(static_cast<mbuf_t>(context));
}

errno_t wifi_tx_errno(int result) {
    switch (result) {
    case -12: return ENOMEM;
    case -22: return EINVAL;
    case -105: return ENOBUFS;
    default: return ENOBUFS;
    }
}

int ethernet_output(mbuf_t m) {
    const size_t length = mbuf_pkthdr_len(m);
    errno_t error = EINVAL;
    if (length >= 14 && length <= 2000) {
        uint32_t csumFlags = 0;
        if (gHwCsum) {
            mbuf_csum_request_flags_t req = 0;
            uint32_t val = 0;
            mbuf_get_csum_requested(m, &req, &val);
            if (req & MBUF_CSUM_REQ_TCP) csumFlags |= NW_CSUM_TX_TCP4;
            if (req & MBUF_CSUM_REQ_UDP) csumFlags |= NW_CSUM_TX_UDP4;
            if (req & MBUF_CSUM_REQ_TCPIPV6) csumFlags |= NW_CSUM_TX_TCP6;
            if (req & MBUF_CSUM_REQ_UDPIPV6) csumFlags |= NW_CSUM_TX_UDP6;
        }
        int wakeNeeded = 0;
        const int result = nw_wifi_tx_packet_ex(m, length, mbuf_read, mbuf_release, csumFlags, &wakeNeeded);
        if (!result) {
            if (gIf) ifnet_stat_increment_out(gIf, 1, static_cast<uint32_t>(length), 0);
            if (wakeNeeded) sheng_wifi_wake();
            return 0;
        }
        if (gTxRefused++ < 8) log(6, "wifi-net: tx frame dropped (queue full rc=%d)", result);
        error = wifi_tx_errno(result);
    }
    mbuf_freem(m);
    if (gIf) ifnet_stat_increment_out(gIf, 0, 0, 1);
    return error;
}

// ---- Apple80211 ioctl / user-client dispatch ----
void fill_channel(channel &c, uint32_t mhz, uint8_t bwCode = NW_BW_UNKNOWN) {
    c.version = 1;
    c.channel = liuqin_wifi_channel_number(mhz);
    c.flags = liuqin_wifi_channel_flags(mhz, bwCode);
}

void fill_result(scan_result &r, const nw_bss_info &b, uint32_t requestBytes) {
    memset(&r, 0, sizeof r);
    r.version = 1;
    fill_channel(r.ch, b.freq_mhz);
    r.noise_known = 1;
    r.noise = -95;
    r.rssi = b.signal_dbm;
    r.snr = (b.signal_dbm > -95) ? static_cast<int16_t>(b.signal_dbm + 95) : 0;
    r.beacon_interval = b.beacon_int;
    r.capability = b.caps;
    memcpy(r.bssid, b.bssid, 6);
    r.ssid_length = b.ssid_len;
    memcpy(r.ssid, b.ssid, 32);
    uint64_t now = 0;
    absolutetime_to_nanoseconds(mach_continuous_time(), &now);
    liuqin_wifi_scan_result_stamp(&r, b.ie, b.ie_len, b.age_ms, now, requestBytes);
    r.rate_count = 0;
}

int copy_out(const apple80211req &rq, const void *src, size_t size) {
    if (rq.req_len == 0 || !rq.req_data) return EINVAL;
    const size_t n = rq.req_len < size ? rq.req_len : size;
    if (rq.req_kernel) {
        memcpy(reinterpret_cast<void *>(rq.req_data), src, n);
        return 0;
    }
    return copyout(src, rq.req_data, n);
}

int answer_value(apple80211req &rq, uint32_t value) {
    if (rq.req_len == 0 || !rq.req_data) {
        rq.req_val = static_cast<int32_t>(value);
        return 0;
    }
    const uint32_t w[2] = { 1u, value };
    return copy_out(rq, w, sizeof w);
}

int answer_bytes(apple80211req &rq, const void *src, uint32_t size) {
    if (!rq.req_data) return EINVAL;
    const uint32_t n = rq.req_len < size ? rq.req_len : size;
    rq.req_len = size;
    if (rq.req_kernel) {
        memcpy(reinterpret_cast<void *>(rq.req_data), src, n);
        return 0;
    }
    return copyout(src, rq.req_data, n);
}

int copy_in(const apple80211req &rq, void *dst, size_t size) {
    if (!rq.req_data) return EINVAL;
    memset(dst, 0, size);
    const size_t n = rq.req_len < size ? rq.req_len : size;
    if (rq.req_kernel) {
        memcpy(dst, reinterpret_cast<const void *>(rq.req_data), n);
        return 0;
    }
    return copyin(rq.req_data, dst, n);
}

int copy_association(const apple80211req &rq, assoc_parameters &out) {
    if (rq.req_len == sizeof(assoc_request)) {
        assoc_request *req = static_cast<assoc_request *>(IOMallocData(sizeof(assoc_request)));
        if (!req) return ENOMEM;
        const int err = copy_in(rq, req, sizeof(assoc_request));
        if (!err) out = req->network;
        memset(req, 0, sizeof(assoc_request));
        IOFreeData(req, sizeof(assoc_request));
        return err;
    }
    if (rq.req_len == sizeof(assoc_request27)) {
        assoc_request27 *req = static_cast<assoc_request27 *>(IOMallocData(sizeof(assoc_request27)));
        if (!req) return ENOMEM;
        const int err = copy_in(rq, req, sizeof(assoc_request27));
        if (!err) out = req->network;
        memset(req, 0, sizeof(assoc_request27));
        IOFreeData(req, sizeof(assoc_request27));
        return err;
    }
    log(4, "wifi-net: unsupported association layout %u bytes", rq.req_len);
    return EINVAL;
}

void country(char cc[3]) {
    cc[0] = 'X'; cc[1] = 'X'; cc[2] = '\0';
    int best = -200;
    nw_bss_info b {};
    for (int i = 0, n = nw_wifi_bss_count(); i < n; ++i) {
        if (nw_wifi_bss_get(i, &b) || b.signal_dbm <= best) continue;
        for (unsigned o = 0; o + 2 <= b.ie_len && o + 2 + b.ie[o + 1] <= b.ie_len; o += 2 + b.ie[o + 1]) {
            if (b.ie[o] == 7 && b.ie[o + 1] >= 2 &&
                b.ie[o + 2] >= 'A' && b.ie[o + 2] <= 'Z' &&
                b.ie[o + 3] >= 'A' && b.ie[o + 3] <= 'Z') {
                cc[0] = static_cast<char>(b.ie[o + 2]);
                cc[1] = static_cast<char>(b.ie[o + 3]);
                best = b.signal_dbm;
                break;
            }
        }
    }
    if (best == -200) {
        char fw[3] = { 'X', 'X', '\0' };
        nw_wifi_country_get(fw);
        if (fw[0] >= 'A' && fw[0] <= 'Z' && fw[1] >= 'A' && fw[1] <= 'Z') {
            cc[0] = fw[0];
            cc[1] = fw[1];
        }
    }
}

int map_state(unsigned s) {
    switch (s) {
    case NW_STA_SCANNING: return 1;
    case NW_STA_AUTH: return 2;
    case NW_STA_ASSOC:
    case NW_STA_KEYS: return 3;
    case NW_STA_UP: return 4;
    default: return 0;
    }
}

int apple80211(bool set, apple80211req &rq) {
    nw_wifi_status st {};
    visible_status(st);
    const int32_t type = rq.req_type;
    union Out {
        uint8_t raw[5120];
        channels_list chans;
        scan_result res;
    };
    Out *outp = static_cast<Out *>(IOMallocData(sizeof(Out)));
    if (!outp) return ENOMEM;
    memset(outp, 0, sizeof(Out));
    struct Free { Out *p; ~Free() { IOFreeData(p, sizeof(Out)); } } freeOut { outp };
    Out &out = *outp;
    uint32_t *w = reinterpret_cast<uint32_t *>(out.raw);

    if (set) {
        switch (type) {
        case kPower: {
            uint32_t in[6] = {};
            if (copy_in(rq, in, sizeof in)) return EFAULT;
            const bool next = in[2] != 0;
            gUserJoin = true;
            nw_wifi_status raw {};
            nw_wifi_status_get(&raw);
            if (next == gPower && (!next || raw.state != NW_STA_OFF)) {
                post_event(kEvPowerChanged, nullptr, 0);
                return 0;
            }
            gPower = next;
            log(6, "wifi-net: power set %u", in[2]);
            if (!gPower) disconnect_user();
            nw_wifi_power(gPower ? 1 : 0);
            sheng_wifi_wake();
            post_event(kEvPowerChanged, nullptr, 0);
            return 0;
        }
        case kScanReq:
        case kScanReqMultiple: {
            if (!gPower) return ENETDOWN;
            if (gLinkSuppressed) {
                nw_wifi_status current {};
                nw_wifi_status_get(&current);
                if (current.state >= NW_STA_AUTH || nw_wifi_teardown_pending()) return EBUSY;
                gLinkSuppressed = false;
            }
            uint32_t ssidLength = 0, scanType = 0, frequencies = 0;
            uint32_t mhz[LIUQIN_WIFI_SCAN_FREQUENCIES];
            const uint8_t *ssid = nullptr;
            if (type == kScanReq) {
                const uint32_t copied = LIUQIN_WIFI_SCAN_ONE_CHANNELS +
                                        LIUQIN_WIFI_SCAN_CHANNELS_READ * LIUQIN_WIFI_SCAN_CHANNEL_ENTRY;
                if (copy_in(rq, out.raw, copied)) return EFAULT;
                memcpy(&ssidLength, out.raw + 16, 4);
                ssid = out.raw + 20;
                memcpy(&scanType, out.raw + 0x34, 4);
                const uint32_t held = rq.req_len < copied ? rq.req_len : copied;
                frequencies = liuqin_wifi_scan_frequencies(
                    out.raw, held, LIUQIN_WIFI_SCAN_ONE_CHANNEL_COUNT, LIUQIN_WIFI_SCAN_ONE_CHANNELS, mhz);
            } else {
                const uint32_t copied = LIUQIN_WIFI_SCAN_MULTIPLE_CHANNELS +
                                        LIUQIN_WIFI_SCAN_CHANNELS_READ * LIUQIN_WIFI_SCAN_CHANNEL_ENTRY;
                static_assert(0x900 >= LIUQIN_WIFI_SCAN_MULTIPLE_CHANNELS +
                              LIUQIN_WIFI_SCAN_CHANNELS_READ * LIUQIN_WIFI_SCAN_CHANNEL_ENTRY &&
                              0x900 + sizeof(liuqin_wifi_scan_multiple) <= sizeof(Out),
                              "parsed scan names fit behind request");
                if (copy_in(rq, out.raw, copied)) return EFAULT;
                auto *names = reinterpret_cast<liuqin_wifi_scan_multiple *>(out.raw + 0x900);
                const uint32_t held = rq.req_len < copied ? rq.req_len : copied;
                if (liuqin_wifi_scan_multiple_parse(out.raw, held, names) != 0) return EINVAL;
                frequencies = liuqin_wifi_scan_frequencies(
                    out.raw, held, LIUQIN_WIFI_SCAN_MULTIPLE_CHANNEL_COUNT, LIUQIN_WIFI_SCAN_MULTIPLE_CHANNELS, mhz);
                scanType = names->scan_type;
                liuqin_wifi_scan_multiple_target(names, &ssid, &ssidLength);
            }
            if (scanType == LIUQIN_WIFI_SCAN_TYPE_CACHED && nw_wifi_bss_count() > 0) {
                gScanCursor = 0;
                gResultsShown = 24;
                return 0;
            }
            const uint64_t now = continuous_ms();
            if (st.state != NW_STA_UP) gLinkUpMs = 0;
            else if (!gLinkUpMs) gLinkUpMs = now;
            const liuqin_wifi_link link = st.state == NW_STA_UP ? LiuqinWifiLinkUp
                                        : st.state >= NW_STA_AUTH ? LiuqinWifiLinkJoining
                                        : LiuqinWifiLinkNone;
            const uint32_t psMode = __atomic_load_n(&gPowerSaveMode, __ATOMIC_ACQUIRE);
            const bool psThrottle = link == LiuqinWifiLinkUp && nw_wifi_bss_count() > 0 &&
                                    (psMode == 1u || psMode == 2u) &&
                                    gLastPsScanMs != 0u && now >= gLastPsScanMs && (now - gLastPsScanMs) < 60000u;
            const uint64_t linkAgeMs = (now >= gLinkUpMs) ? (now - gLinkUpMs) : 0ULL;
            if (psThrottle || !liuqin_wifi_scan_on_air(&gAir, link, linkAgeMs, nw_wifi_bss_count() > 0, mhz, frequencies, now)) {
                if (!gCachedScan) gCachedScan = thread_call_allocate(cached_scan_done, nullptr);
                __atomic_store_n(&gScanning, 1u, __ATOMIC_RELEASE);
                gScanCursor = 0;
                gResultsShown = 24;
                uint64_t at = 0;
                clock_interval_to_deadline(2000, kMillisecondScale, &at);
                thread_call_enter_delayed(gCachedScan, at);
                return 0;
            }
            const bool merged = __atomic_load_n(&gScanning, __ATOMIC_ACQUIRE) != 0;
            __atomic_store_n(&gScanning, 1u, __ATOMIC_RELEASE);
            gScanCursor = 0;
            gResultsShown = link == LiuqinWifiLinkNone ? 0 : 24;
            const int rc = nw_wifi_scan_frequencies(
                ssid && ssidLength && ssidLength <= 32 ? ssid : nullptr,
                ssid && ssidLength <= 32 ? ssidLength : 0,
                frequencies ? mhz : nullptr, frequencies);
            if (rc) {
                __atomic_store_n(&gScanning, 0u, __ATOMIC_RELEASE);
                return ENETDOWN;
            }
            if (!merged) {
                liuqin_wifi_air_mark(&gAir, mhz, frequencies, now);
                gLastPsScanMs = now;
            }
            sheng_wifi_wake();
            return 0;
        }
        case kAssociate: {
            assoc_parameters a {};
            struct Clear { assoc_parameters &p; ~Clear() { memset(&p, 0, sizeof p); } } clear { a };
            int error = copy_association(rq, a);
            if (error) return error;
            if (!a.ssid_length || a.ssid_length > 32 || a.key_length > 64) return EINVAL;
            if (a.key_length && !((a.key_cipher == 6 && a.key_length == 32) ||
                                  (a.key_cipher == 10 && a.key_length >= 8 && a.key_length <= 63))) {
                return EINVAL;
            }
            const bool hasBssid = (a.bssid[0] | a.bssid[1] | a.bssid[2] | a.bssid[3] | a.bssid[4] | a.bssid[5]) != 0;
            const bool hasKey = a.key_length != 0 && a.key_length <= 64;
            if (!gPower) return ENETDOWN;
            nw_wifi_status current {};
            nw_wifi_status_get(&current);
            if (current.state >= NW_STA_AUTH) {
                error = drain_disconnect();
                if (error) return error;
                if (!gPower) return ENETDOWN;
            } else if (nw_wifi_teardown_pending()) {
                error = wait_teardown();
                if (error) return error;
                if (!gPower) return ENETDOWN;
            }
            char pass[65] = {};
            if (hasKey) memcpy(pass, a.key, a.key_length);
            unsigned keyLength = a.key_length;
            if (hasKey && a.key_cipher == 6 && a.key_length == 32) {
                static const char hex[] = "0123456789abcdef";
                for (int i = 0; i < 32; ++i) {
                    pass[2 * i] = hex[a.key[i] >> 4];
                    pass[2 * i + 1] = hex[a.key[i] & 15];
                }
                keyLength = 64;
            }
            gAssocResult = kAssocPending;
            gAssocModern = (rq.req_len == sizeof(assoc_request27));
            gUserJoin = true;
            gLinkSuppressed = false;
            __atomic_store_n(&gJoinPending, true, __ATOMIC_RELEASE);
            log(6, "wifi-net: join layout=%u ssid_len=%u bssid=%d key_len=%u cipher=%u",
                rq.req_len, a.ssid_length, hasBssid ? 1 : 0, a.key_length, a.key_cipher);
            gKeyed = hasKey;
            const int r = nw_wifi_connect(a.ssid, a.ssid_length, hasBssid ? a.bssid : nullptr,
                                          hasKey ? pass : nullptr, hasKey ? keyLength : 0);
            if (!r) sheng_wifi_wake();
            else {
                gAssocResult = kAssocFailed;
                __atomic_store_n(&gJoinPending, false, __ATOMIC_RELEASE);
            }
            memset(pass, 0, sizeof pass);
            return r ? EINVAL : 0;
        }
        case kDisassociate:
        case kDeauth:
            log(6, "wifi-net: leave");
            disconnect_user();
            return 0;
        case kPowerSave: {
            uint32_t mode = 0;
            if (rq.req_len >= 8 && rq.req_data) {
                uint32_t v[2] = {};
                if (copy_in(rq, v, sizeof v)) return EFAULT;
                mode = v[1];
            } else if (rq.req_len >= 4 && rq.req_data) {
                if (copy_in(rq, &mode, sizeof mode)) return EFAULT;
            } else {
                mode = static_cast<uint32_t>(rq.req_val);
            }
            if (mode > 7u) return EINVAL;
            const uint32_t prev = __atomic_exchange_n(&gPowerSaveMode, mode, __ATOMIC_ACQ_REL);
            if (mode != 0u && prev == 0u) nw_wifi_buffer_pool_trim();
            return 0;
        }
        case kScanCacheClear:
            memset(&gAir, 0, sizeof gAir);
            gLastPsScanMs = 0;
            return 0;
        case kLocale:
        case kCountryCode:
        case kAuthType:
        case kCipherKey:
        case kAbortScan:
            return 0;
        case kVirtualIfState: {
            if (rq.req_len != sizeof gVirtualIfState || !rq.req_data) return EINVAL;
            uint32_t vif[5] = {};
            if (copy_in(rq, vif, sizeof vif)) return EFAULT;
            memcpy(gVirtualIfState, vif, sizeof gVirtualIfState);
            return 0;
        }
        case kProtocolCleanupComplete: {
            uint32_t id = 0;
            if (rq.req_len >= sizeof id && rq.req_data) {
                if (copy_in(rq, &id, sizeof id)) return EFAULT;
            } else {
                id = static_cast<uint32_t>(rq.req_val);
            }
            gLastCleanedConnectionId = id;
            return 0;
        }
        default:
            return EOPNOTSUPP;
        }
    }

    switch (type) {
    case kPower:
        w[0] = 1; w[1] = 1; w[2] = (gPower && st.state != NW_STA_OFF) ? 1u : 0u;
        return copy_out(rq, w, 24);
    case kState:
        return answer_value(rq, static_cast<uint32_t>(gPower ? map_state(st.state) : 0));
    case kOpMode:
        return answer_value(rq, 1u);
    case kAuthType:
        w[0] = 1; w[1] = 1; w[2] = gKeyed ? 0x10u : 0u; w[3] = 0;
        return copy_out(rq, w, 16);
    case kPowerSave:
        return answer_value(rq, __atomic_load_n(&gPowerSaveMode, __ATOMIC_ACQUIRE));
    case kCardCaps:
        liuqin_wifi_caps_fill(out.raw);
        return answer_bytes(rq, out.raw, LIUQIN_WIFI_CAPS_BYTES);
    case kPhyMode:
        w[0] = 1;
        w[1] = LIUQIN_APPLE80211_SUPPORTED_MODES;
        w[2] = st.state == NW_STA_UP ? liuqin_wifi_apple_phy_mode(st.phy_mode, st.freq_mhz) : 0u;
        return copy_out(rq, w, 12);
    case kSsid:
        if (st.state < NW_STA_ASSOC) return ENOENT;
        return answer_bytes(rq, st.ssid, st.ssid_len);
    case kBssid:
        if (st.state < NW_STA_ASSOC) return ENOENT;
        return answer_bytes(rq, st.bssid, 6);
    case kChannel:
        if (st.state < NW_STA_AUTH) return ENOENT;
        w[0] = 1;
        fill_channel(*reinterpret_cast<channel *>(out.raw + 4), st.freq_mhz, st.bw_code);
        return copy_out(rq, w, 16);
    case kRssi:
    case kNoise: {
        if (type == kRssi && st.state != NW_STA_UP) return ENOENT;
        const uint32_t v = static_cast<uint32_t>(type == kRssi ? static_cast<int32_t>(st.signal_dbm) : -95);
        w[0] = 1; w[1] = 1; w[2] = 0;
        for (int i = 3; i < 13; ++i) w[i] = v;
        return copy_out(rq, w, 13 * 4);
    }
    case kRate:
        return answer_value(rq, st.state == NW_STA_UP ? st.tx_rate_100kbps / 10u : 0u);
    case kMcs:
        return answer_value(rq, st.state == NW_STA_UP ? st.mcs : 0u);
    case kTxPower:
        return answer_value(rq, 15u);
    case kDriverVersion:
    case kHardwareVersion: {
        const char *v = (type == kDriverVersion) ? "liuqin-ath11k 1" : "WCN6855";
        strlcpy(reinterpret_cast<char *>(out.raw), v, 256);
        return copy_out(rq, out.raw, 256);
    }
    case kCountryCode: {
        char cc[3];
        country(cc);
        return answer_bytes(rq, cc, 3);
    }
    case kAssociateResult:
        return answer_value(rq, static_cast<uint32_t>(gAssocResult));
    case kSupportedChannels:
    case kHwSupportedChannels: {
        out.chans.version = 1;
        unsigned n = 0;
        const uint16_t *known = nullptr;
        const size_t count = liuqin_wifi_supported_frequencies(&known);
        for (size_t i = 0; i < count; ++i) {
            fill_channel(out.chans.list[n], known[i]);
            out.chans.list[n].flags |= LIUQIN_APPLE80211_C_FLAG_ACTIVE;
            ++n;
        }
        out.chans.count = n;
        return copy_out(rq, &out.chans, sizeof out.chans);
    }
    case kScanResult: {
        nw_bss_info b {};
        const int count = nw_wifi_bss_count();
        do {
            if (count <= 0 || gScanCursor >= static_cast<unsigned>(count) ||
                nw_wifi_bss_get(static_cast<int>(gScanCursor), &b)) {
                gScanCursor = 0;
                return EIO;
            }
            ++gScanCursor;
        } while (liuqin_wifi_held_stale(b.age_ms));
        fill_result(out.res, b, rq.req_len);
        if (gResultsShown < 24) {
            ++gResultsShown;
            log(6, "wifi-net: scan result %u: %u MHz %d dBm '%.*s'",
                gScanCursor, b.freq_mhz, b.signal_dbm, b.ssid_len, reinterpret_cast<const char *>(b.ssid));
        }
        return copy_out(rq, &out.res, sizeof out.res);
    }
    case kCurrentNetwork: {
        if (st.state < NW_STA_ASSOC) return ENOENT;
        nw_bss_info b {};
        const int count = nw_wifi_bss_count();
        for (int i = 0; i < count; ++i) {
            if (!nw_wifi_bss_get(i, &b) && memcmp(b.bssid, st.bssid, 6) == 0) {
                fill_result(out.res, b, rq.req_len);
                out.res.rssi = st.signal_dbm;
                out.res.snr = (st.signal_dbm > -95 && st.signal_dbm < 0)
                                  ? static_cast<int16_t>(st.signal_dbm + 95) : 0;
                return copy_out(rq, &out.res, sizeof out.res);
            }
        }
        return ENOENT;
    }
    case kChannelsInfo: {
        const uint32_t hdr[4] = { 1, 0, 0, 0 };
        return copy_out(rq, hdr, sizeof hdr);
    }
    case kDeviceTypeInDhcpAllow: {
        if (rq.req_len == 0 || !rq.req_data) { rq.req_val = 0; return 0; }
        const uint32_t allow = 0;
        return copy_out(rq, &allow, sizeof allow);
    }
    case kConnectionId: {
        const uint32_t id = (st.state == NW_STA_UP) ? gConnectionId : 0u;
        if (rq.req_len == 0 || !rq.req_data) { rq.req_val = static_cast<int32_t>(id); return 0; }
        return copy_out(rq, &id, sizeof id);
    }
    default:
        return EOPNOTSUPP;
    }
}

int wifi_ioctl_request(unsigned long cmd, void *data) {
    if ((cmd != LIUQIN_SIOCGA80211 && cmd != LIUQIN_SIOCSA80211) || !data) return ENOTTY;
    auto *rq = static_cast<apple80211req *>(data);
    rq->req_kernel = 0;
    return apple80211(cmd == LIUQIN_SIOCSA80211, *rq);
}

int wifi_kernel_request(unsigned long cmd, void *req, void *buf, uint32_t bufLen) {
    if ((cmd != LIUQIN_SIOCGA80211 && cmd != LIUQIN_SIOCSA80211) || !req) return ENOTTY;
    auto *rq = static_cast<apple80211req *>(req);
    rq->req_kernel = 1;
    rq->req_data = reinterpret_cast<user_addr_t>(buf);
    if (rq->req_len > bufLen) rq->req_len = bufLen;
    return apple80211(cmd == LIUQIN_SIOCSA80211, *rq);
}

void trafficLog(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "liuqin-wifi-net");
    uint32_t hwCsumArg = 1;
    if (PE_parse_boot_argn("wifi-hw-csum", &hwCsumArg, sizeof hwCsumArg)) gHwCsum = (hwCsumArg != 0);

    bool attached = false;
    for (unsigned waited = 0;
         !(attached = sheng_ethernet_wifi_attach(ethernet_output, wifi_ioctl_request, wifi_kernel_request)) &&
         waited < 30000;
         waited += 100) {
        IOSleep(100);
    }
    if (!attached) {
        log(3, "wifi-net: LiuqinIdentityEthernet not ready after 30s");
        return;
    }
    gIf = sheng_ethernet_ifnet();
    nw_wifi_set_events(&gEvents);
    log(6, "wifi-net: attached IO80211 bridge to en0 mac=%02x:%02x:%02x:%02x:%02x:%02x hwcsum=%u",
        gMac[0], gMac[1], gMac[2], gMac[3], gMac[4], gMac[5], gHwCsum ? 1u : 0u);
    post_event(kEvPowerChanged, nullptr, 0);

    bool initialScan = false;
    for (unsigned second = 1;; ++second) {
        IOSleep(1000);
        if (!gIf) gIf = sheng_ethernet_ifnet();
        if (!initialScan && !gUserJoin) {
            initialScan = true;
            IOSleep(1000);
            const int rc = nw_wifi_scan(nullptr, 0);
            sheng_wifi_wake();
            log(6, "wifi-net: initial scan triggered rc=%d", rc);
        }
        nw_wifi_status st {};
        nw_wifi_status_get(&st);
        if (st.state == NW_STA_UP && second % 15 == 0 && gIf) {
            char ip[32] = "none";
            ifaddr_t *list = nullptr;
            if (!ifnet_get_address_list_family(gIf, &list, AF_INET) && list) {
                if (list[0]) {
                    struct sockaddr_in a {};
                    if (!ifaddr_address(list[0], reinterpret_cast<struct sockaddr *>(&a), sizeof a)) {
                        const uint8_t *b = reinterpret_cast<const uint8_t *>(&a.sin_addr);
                        snprintf(ip, sizeof ip, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
                    }
                }
                ifnet_free_address_list(list);
            }
            struct ifnet_stats_param stats {};
            ifnet_stat(gIf, &stats);
            log(6, "wifi-net: en0 ip=%s rx=%llu tx=%llu rssi=%d freq=%u rate=%uMbps",
                ip, static_cast<unsigned long long>(stats.packets_in),
                static_cast<unsigned long long>(stats.packets_out),
                st.signal_dbm, st.freq_mhz, st.tx_rate_100kbps / 10u);
        }
    }
}

} // namespace

extern "C" void sheng_wifi_net_start(const uint8_t mac[6]) {
    if (gGrp) return;
    memcpy(gMac, mac, 6);
    gGrp = lck_grp_alloc_init("wifi-net", LCK_GRP_ATTR_NULL);
    gLock = lck_mtx_alloc_init(gGrp, LCK_ATTR_NULL);
    thread_t t = nullptr;
    if (kernel_thread_start(trafficLog, nullptr, &t) == KERN_SUCCESS) thread_deallocate(t);
}
