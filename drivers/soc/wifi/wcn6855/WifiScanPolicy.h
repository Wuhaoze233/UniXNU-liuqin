/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Scan caching, post-join settle guard, and per-channel rescan cooldown for WCN6855 Wi-Fi.
 * Prevents off-channel background scans from dropping 4-way handshake or DHCP packets while joining. */
#ifndef LIUQIN_WIFI_SCAN_POLICY_H
#define LIUQIN_WIFI_SCAN_POLICY_H

#include <stddef.h>
#include <stdint.h>
#ifndef __cplusplus
#include <stdbool.h>
#endif

#define LIUQIN_WIFI_HELD_MS 60000u
#define LIUQIN_WIFI_LINK_SETTLE_MS 15000u
#define LIUQIN_WIFI_RESCAN_MS 20000u
#define LIUQIN_WIFI_AIR_CHANNELS 64u

struct liuqin_wifi_air {
    uint64_t every_ms;
    uint32_t mhz[LIUQIN_WIFI_AIR_CHANNELS];
    uint64_t at_ms[LIUQIN_WIFI_AIR_CHANNELS];
};

enum liuqin_wifi_link { LiuqinWifiLinkNone, LiuqinWifiLinkJoining, LiuqinWifiLinkUp };

static inline bool liuqin_wifi_held_stale(uint32_t age_ms)
{
    return age_ms > LIUQIN_WIFI_HELD_MS;
}

static inline void liuqin_wifi_air_mark(struct liuqin_wifi_air *air, const uint32_t *mhz, size_t count, uint64_t now_ms)
{
    if (!count) {
        air->every_ms = now_ms;
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        size_t place = 0u;
        for (size_t slot = 0; slot < LIUQIN_WIFI_AIR_CHANNELS; ++slot) {
            if (air->mhz[slot] == mhz[i]) {
                place = slot;
                break;
            }
            if (air->at_ms[slot] < air->at_ms[place]) place = slot;
        }
        air->mhz[place] = mhz[i];
        air->at_ms[place] = now_ms;
    }
}

static inline bool liuqin_wifi_air_recent(uint64_t at_ms, uint64_t now_ms)
{
    return at_ms && now_ms >= at_ms && (now_ms - at_ms) < LIUQIN_WIFI_RESCAN_MS;
}

static inline bool liuqin_wifi_scan_on_air(
    const struct liuqin_wifi_air *air, enum liuqin_wifi_link link, uint64_t link_ms, bool held,
    const uint32_t *mhz, size_t count, uint64_t now_ms
)
{
    if (link == LiuqinWifiLinkNone || !held) return true;
    if (link == LiuqinWifiLinkJoining || link_ms < LIUQIN_WIFI_LINK_SETTLE_MS) return false;
    if (liuqin_wifi_air_recent(air->every_ms, now_ms)) return false;
    if (!count) return true;
    for (size_t i = 0; i < count; ++i) {
        size_t slot = 0u;
        while (slot < LIUQIN_WIFI_AIR_CHANNELS && air->mhz[slot] != mhz[i]) ++slot;
        if (slot == LIUQIN_WIFI_AIR_CHANNELS || !liuqin_wifi_air_recent(air->at_ms[slot], now_ms)) return true;
    }
    return false;
}

#endif
