/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Apple80211 scan request parsing and card capability bitmap for macOS 27.3 (26C5035r).
 * Portable pure-C header; host-tested under C11 ASAN/UBSAN by tests/wifi/test_apple80211_and_scan.py. */
#ifndef LIUQIN_WIFI_SCAN_H
#define LIUQIN_WIFI_SCAN_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define LIUQIN_WIFI_CAPS_BYTES 12u
#define LIUQIN_WIFI_CAP_TKIP 1u
#define LIUQIN_WIFI_CAP_WPA1 13u
#define LIUQIN_WIFI_CAP_NAMED_SCAN 22u
#define LIUQIN_WIFI_CAP_SCAN_DONE_EVENT 46u
#define LIUQIN_WIFI_CAP_MFP_CAPABLE 48u
#define LIUQIN_WIFI_CAP_MFP_REQUIRED 49u
#define LIUQIN_WIFI_CAP_SAE 75u
#define LIUQIN_WIFI_CAP_SAE_SHA256 76u

static inline void liuqin_wifi_caps_fill(uint8_t caps[LIUQIN_WIFI_CAPS_BYTES])
{
    static const uint8_t has[] = {
        LIUQIN_WIFI_CAP_TKIP, 2u, 3u, 6u, 9u, 10u, LIUQIN_WIFI_CAP_WPA1, 14u, 17u, 19u,
        LIUQIN_WIFI_CAP_NAMED_SCAN, LIUQIN_WIFI_CAP_SCAN_DONE_EVENT,
        LIUQIN_WIFI_CAP_MFP_CAPABLE, LIUQIN_WIFI_CAP_MFP_REQUIRED,
        LIUQIN_WIFI_CAP_SAE, LIUQIN_WIFI_CAP_SAE_SHA256,
    };
    memset(caps, 0, LIUQIN_WIFI_CAPS_BYTES);
    for (size_t i = 0; i < sizeof(has); ++i) {
        caps[has[i] / 8u] |= (uint8_t)(1u << (has[i] % 8u));
    }
}

#define LIUQIN_WIFI_SCAN_MULTIPLE_BYTES 0x14e8u
#define LIUQIN_WIFI_SCAN_SSID_COUNT 0x8u
#define LIUQIN_WIFI_SCAN_SSIDS 0xcu
#define LIUQIN_WIFI_SCAN_SSID_ENTRY 40u
#define LIUQIN_WIFI_SCAN_SSID_MAX 10u
#define LIUQIN_WIFI_SCAN_TYPE 0x200u
#define LIUQIN_WIFI_SCAN_TYPE_CACHED 3u

struct liuqin_wifi_scan_multiple {
    uint32_t named;
    uint32_t wildcard;
    uint32_t scan_type;
    uint8_t length[LIUQIN_WIFI_SCAN_SSID_MAX];
    uint8_t ssid[LIUQIN_WIFI_SCAN_SSID_MAX][32];
};

static inline uint32_t liuqin_wifi_scan_u32(const uint8_t *at)
{
    uint32_t v;
    memcpy(&v, at, 4u);
    return v;
}

static inline int liuqin_wifi_scan_multiple_parse(
    const uint8_t *req, size_t size, struct liuqin_wifi_scan_multiple *out
)
{
    memset(out, 0, sizeof(*out));
    if (!req || size < LIUQIN_WIFI_SCAN_TYPE + 4u) return -1;
    const uint32_t count = liuqin_wifi_scan_u32(req + LIUQIN_WIFI_SCAN_SSID_COUNT);
    if (count > LIUQIN_WIFI_SCAN_SSID_MAX) return -1;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *entry = req + LIUQIN_WIFI_SCAN_SSIDS + i * LIUQIN_WIFI_SCAN_SSID_ENTRY;
        const uint32_t length = liuqin_wifi_scan_u32(entry + 4u);
        if (length > 32u) return -1;
        if (!length) {
            out->wildcard = 1u;
            continue;
        }
        out->length[out->named] = (uint8_t)length;
        memcpy(out->ssid[out->named], entry + 8u, length);
        ++out->named;
    }
    out->scan_type = liuqin_wifi_scan_u32(req + LIUQIN_WIFI_SCAN_TYPE);
    return 0;
}

static inline void liuqin_wifi_scan_multiple_target(
    const struct liuqin_wifi_scan_multiple *s, const uint8_t **ssid, uint32_t *length
)
{
    if (s->named == 1u && !s->wildcard) {
        *ssid = s->ssid[0];
        *length = s->length[0];
        return;
    }
    *ssid = NULL;
    *length = 0u;
}

#define LIUQIN_WIFI_SCAN_ONE_CHANNEL_COUNT 0x44u
#define LIUQIN_WIFI_SCAN_ONE_CHANNELS 0x48u
#define LIUQIN_WIFI_SCAN_MULTIPLE_CHANNEL_COUNT 0x210u
#define LIUQIN_WIFI_SCAN_MULTIPLE_CHANNELS 0x214u
#define LIUQIN_WIFI_SCAN_CHANNEL_ENTRY 12u
#define LIUQIN_WIFI_SCAN_CHANNELS_READ 128u
#define LIUQIN_WIFI_SCAN_FREQUENCIES 64u
#define LIUQIN_WIFI_CHANNEL_2GHZ 0x8u
#define LIUQIN_WIFI_CHANNEL_5GHZ 0x10u

static inline uint32_t liuqin_wifi_channel_mhz(uint32_t channel, uint32_t flags)
{
    if (flags & LIUQIN_WIFI_CHANNEL_2GHZ) {
        if (channel == 14u) return 2484u;
        return (channel >= 1u && channel <= 13u) ? (2407u + 5u * channel) : 0u;
    }
    if (flags & LIUQIN_WIFI_CHANNEL_5GHZ) {
        return (channel >= 1u && channel <= 196u) ? (5000u + 5u * channel) : 0u;
    }
    return 0u;
}

static inline uint32_t liuqin_wifi_scan_frequencies(
    const uint8_t *req, size_t size, uint32_t count_at, uint32_t list_at,
    uint32_t mhz[LIUQIN_WIFI_SCAN_FREQUENCIES]
)
{
    if (!req || size < (size_t)count_at + 4u) return 0u;
    const uint32_t count = liuqin_wifi_scan_u32(req + count_at);
    if (!count || count > LIUQIN_WIFI_SCAN_CHANNELS_READ ||
        size < (size_t)list_at + (size_t)count * LIUQIN_WIFI_SCAN_CHANNEL_ENTRY) {
        return 0u;
    }
    uint32_t n = 0u;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *entry = req + list_at + i * LIUQIN_WIFI_SCAN_CHANNEL_ENTRY;
        const uint32_t f = liuqin_wifi_channel_mhz(liuqin_wifi_scan_u32(entry + 4u), liuqin_wifi_scan_u32(entry + 8u));
        if (!f) continue;
        uint32_t seen = 0u;
        for (uint32_t k = 0; k < n; ++k) seen |= (mhz[k] == f);
        if (seen) continue;
        if (n == LIUQIN_WIFI_SCAN_FREQUENCIES) return 0u;
        mhz[n++] = f;
    }
    return n;
}

#endif
