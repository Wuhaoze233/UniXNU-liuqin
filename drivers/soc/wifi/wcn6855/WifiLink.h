/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure C Apple80211 link-metadata and channel helpers for WCN6855 (Xiaomi Pad 6 Pro, liuqin).
 * Maps Ath12kWifi's structured nw_wifi_status fields (phy_mode, bw_code, freq_mhz) to macOS 27.3
 * (26C5035r) Apple80211 PHY mode masks, channel flags, channel numbers, and 2.4/5 GHz channel lists. */
#ifndef LIUQIN_WIFI_LINK_H
#define LIUQIN_WIFI_LINK_H

#include <stddef.h>
#include <stdint.h>
#include "nw_abi.h"

/* Apple80211 PHY mode bitmask (verified on macOS 27.3 / 26C5035r). */
#define LIUQIN_APPLE80211_MODE_AUTO 0x01u
#define LIUQIN_APPLE80211_MODE_11A  0x02u
#define LIUQIN_APPLE80211_MODE_11B  0x04u
#define LIUQIN_APPLE80211_MODE_11G  0x08u
#define LIUQIN_APPLE80211_MODE_11N  0x10u
#define LIUQIN_APPLE80211_MODE_11AC 0x80u
#define LIUQIN_APPLE80211_MODE_11AX 0x100u
#define LIUQIN_APPLE80211_MODE_11BE 0x200u

/* WCN6855 supports 802.11a/b/g/n/ac/ax (Wi-Fi 6 / 6E dual-band 2.4 + 5 GHz). */
#define LIUQIN_APPLE80211_SUPPORTED_MODES ( \
    LIUQIN_APPLE80211_MODE_AUTO | LIUQIN_APPLE80211_MODE_11A | \
    LIUQIN_APPLE80211_MODE_11B  | LIUQIN_APPLE80211_MODE_11G | \
    LIUQIN_APPLE80211_MODE_11N  | LIUQIN_APPLE80211_MODE_11AC | \
    LIUQIN_APPLE80211_MODE_11AX)

/* Apple80211 channel flags. */
#define LIUQIN_APPLE80211_C_FLAG_20MHZ  0x0002u
#define LIUQIN_APPLE80211_C_FLAG_40MHZ  0x0004u
#define LIUQIN_APPLE80211_C_FLAG_2GHZ   0x0008u
#define LIUQIN_APPLE80211_C_FLAG_5GHZ   0x0010u
#define LIUQIN_APPLE80211_C_FLAG_ACTIVE 0x0080u
#define LIUQIN_APPLE80211_C_FLAG_80MHZ  0x0400u
#define LIUQIN_APPLE80211_C_FLAG_160MHZ 0x0800u
#define LIUQIN_APPLE80211_C_FLAG_6GHZ   0x2000u

static inline uint32_t liuqin_wifi_apple_phy_mode(uint8_t nw_phy_mode, uint32_t freq_mhz)
{
    switch (nw_phy_mode) {
    case NW_PHY_11A:  return LIUQIN_APPLE80211_MODE_11A;
    case NW_PHY_11B:  return LIUQIN_APPLE80211_MODE_11B;
    case NW_PHY_11G:  return LIUQIN_APPLE80211_MODE_11G;
    case NW_PHY_11N:  return LIUQIN_APPLE80211_MODE_11N;
    case NW_PHY_11AC: return LIUQIN_APPLE80211_MODE_11AC;
    case NW_PHY_11AX: return LIUQIN_APPLE80211_MODE_11AX;
    case NW_PHY_11BE: return LIUQIN_APPLE80211_MODE_11BE;
    default:          return freq_mhz >= 4900u ? LIUQIN_APPLE80211_MODE_11A : LIUQIN_APPLE80211_MODE_11G;
    }
}

static inline uint32_t liuqin_wifi_channel_number(uint32_t mhz)
{
    if (mhz >= 5955u && mhz <= 7115u) return (mhz - 5950u) / 5u;
    if (mhz == 5935u) return 2u;
    if (mhz >= 4900u) return (mhz - 5000u) / 5u;
    if (mhz == 2484u) return 14u;
    if (mhz >= 2412u && mhz <= 2472u) return (mhz - 2407u) / 5u;
    return 0u;
}

static inline uint32_t liuqin_wifi_channel_flags(uint32_t mhz, uint8_t bw_code)
{
    const uint32_t band = mhz >= 5925u ? LIUQIN_APPLE80211_C_FLAG_6GHZ
                        : mhz >= 4900u ? LIUQIN_APPLE80211_C_FLAG_5GHZ
                        : LIUQIN_APPLE80211_C_FLAG_2GHZ;
    uint32_t width = LIUQIN_APPLE80211_C_FLAG_20MHZ;
    switch (bw_code) {
    case NW_BW_40:  width = LIUQIN_APPLE80211_C_FLAG_40MHZ; break;
    case NW_BW_80:  width = LIUQIN_APPLE80211_C_FLAG_80MHZ; break;
    case NW_BW_160:
    case NW_BW_320: width = LIUQIN_APPLE80211_C_FLAG_160MHZ; break;
    default:        width = LIUQIN_APPLE80211_C_FLAG_20MHZ; break;
    }
    return band | width;
}

static inline size_t liuqin_wifi_supported_frequencies(const uint16_t **out)
{
    static const uint16_t freqs[] = {
        /* 2.4 GHz: ch 1-13 */
        2412, 2417, 2422, 2427, 2432, 2437, 2442, 2447, 2452, 2457, 2462, 2467, 2472,
        /* 5 GHz UNII-1: ch 36-48 */
        5180, 5200, 5220, 5240,
        /* 5 GHz UNII-2A: ch 52-64 */
        5260, 5280, 5300, 5320,
        /* 5 GHz UNII-2C: ch 100-144 */
        5500, 5520, 5540, 5560, 5580, 5600, 5620, 5640, 5660, 5680, 5700, 5720,
        /* 5 GHz UNII-3: ch 149-165 */
        5745, 5765, 5785, 5805, 5825,
    };
    if (out) *out = freqs;
    return sizeof(freqs) / sizeof(freqs[0]);
}

#endif
