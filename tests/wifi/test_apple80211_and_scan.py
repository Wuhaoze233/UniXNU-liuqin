#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile and run C11 ASAN/UBSAN host tests for WCN6855 Apple80211 headers."""
from __future__ import annotations

from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
WIFI_DIR = ROOT / 'drivers/soc/wifi/wcn6855'

# Minimal offline stub matching UniXNU/Ath12kWifi@aa9a1b02 include/nw_abi.h enums.
NW_ABI_STUB = r'''
#ifndef NW_ABI_H
#define NW_ABI_H
#include <stdint.h>
#include <stddef.h>
enum { NW_PHY_NONE = 0, NW_PHY_11A = 1, NW_PHY_11B = 2, NW_PHY_11G = 3, NW_PHY_11N = 4, NW_PHY_11AC = 5, NW_PHY_11AX = 6, NW_PHY_11BE = 7 };
enum { NW_BW_UNKNOWN = 0, NW_BW_20 = 1, NW_BW_40 = 2, NW_BW_80 = 3, NW_BW_160 = 4, NW_BW_320 = 5 };
#endif
'''

TEST_SRC = r'''
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "WifiLink.h"
#include "WifiScan.h"
#include "WifiScanPolicy.h"
#include "WifiScanResult.h"

_Static_assert(sizeof(struct liuqin_wifi_channel) == 12u, "channel layout");
_Static_assert(sizeof(struct liuqin_wifi_scan_result) == LIUQIN_WIFI_SCAN_RESULT_BYTES, "26C5035r scan result bytes");
_Static_assert(offsetof(struct liuqin_wifi_scan_result, ssid_length) == 0x60u, "ssid_length offset");
_Static_assert(offsetof(struct liuqin_wifi_scan_result, age_ms) == 0x84u, "age_ms offset");
_Static_assert(offsetof(struct liuqin_wifi_scan_result, elements) == LIUQIN_WIFI_SCAN_ELEMENTS, "elements offset");
_Static_assert(offsetof(struct liuqin_wifi_scan_result, timestamp) == LIUQIN_WIFI_SCAN_TIMESTAMP, "timestamp offset");

static void put_u32(uint8_t *dst, uint32_t v)
{
    memcpy(dst, &v, 4u);
}

static bool bit_set(const uint8_t caps[LIUQIN_WIFI_CAPS_BYTES], uint8_t bit)
{
    return (caps[bit / 8u] & (uint8_t)(1u << (bit % 8u))) != 0u;
}

static void test_link_and_channels(void)
{
    assert(liuqin_wifi_apple_phy_mode(NW_PHY_11A, 5180u) == LIUQIN_APPLE80211_MODE_11A);
    assert(liuqin_wifi_apple_phy_mode(NW_PHY_11B, 2412u) == LIUQIN_APPLE80211_MODE_11B);
    assert(liuqin_wifi_apple_phy_mode(NW_PHY_11G, 2437u) == LIUQIN_APPLE80211_MODE_11G);
    assert(liuqin_wifi_apple_phy_mode(NW_PHY_11N, 2462u) == LIUQIN_APPLE80211_MODE_11N);
    assert(liuqin_wifi_apple_phy_mode(NW_PHY_11AC, 5180u) == LIUQIN_APPLE80211_MODE_11AC);
    assert(liuqin_wifi_apple_phy_mode(NW_PHY_11AX, 5745u) == LIUQIN_APPLE80211_MODE_11AX);
    assert(liuqin_wifi_apple_phy_mode(NW_PHY_11BE, 5745u) == LIUQIN_APPLE80211_MODE_11BE);
    assert(liuqin_wifi_apple_phy_mode(NW_PHY_NONE, 2412u) == LIUQIN_APPLE80211_MODE_11G);
    assert(liuqin_wifi_apple_phy_mode(NW_PHY_NONE, 5180u) == LIUQIN_APPLE80211_MODE_11A);

    assert(liuqin_wifi_channel_number(2412u) == 1u);
    assert(liuqin_wifi_channel_number(2437u) == 6u);
    assert(liuqin_wifi_channel_number(2472u) == 13u);
    assert(liuqin_wifi_channel_number(2484u) == 14u);
    assert(liuqin_wifi_channel_number(5180u) == 36u);
    assert(liuqin_wifi_channel_number(5745u) == 149u);
    assert(liuqin_wifi_channel_number(5825u) == 165u);
    assert(liuqin_wifi_channel_number(5935u) == 2u);
    assert(liuqin_wifi_channel_number(5955u) == 1u);
    assert(liuqin_wifi_channel_number(7115u) == 233u);
    assert(liuqin_wifi_channel_number(2400u) == 0u);

    assert(liuqin_wifi_channel_flags(2412u, NW_BW_20) ==
           (LIUQIN_APPLE80211_C_FLAG_2GHZ | LIUQIN_APPLE80211_C_FLAG_20MHZ));
    assert(liuqin_wifi_channel_flags(2437u, NW_BW_40) ==
           (LIUQIN_APPLE80211_C_FLAG_2GHZ | LIUQIN_APPLE80211_C_FLAG_40MHZ));
    assert(liuqin_wifi_channel_flags(5180u, NW_BW_80) ==
           (LIUQIN_APPLE80211_C_FLAG_5GHZ | LIUQIN_APPLE80211_C_FLAG_80MHZ));
    assert(liuqin_wifi_channel_flags(5500u, NW_BW_160) ==
           (LIUQIN_APPLE80211_C_FLAG_5GHZ | LIUQIN_APPLE80211_C_FLAG_160MHZ));
    assert(liuqin_wifi_channel_flags(5955u, NW_BW_320) ==
           (LIUQIN_APPLE80211_C_FLAG_6GHZ | LIUQIN_APPLE80211_C_FLAG_160MHZ));

    const uint16_t *freqs = NULL;
    const size_t n = liuqin_wifi_supported_frequencies(&freqs);
    assert(n == 38u && freqs != NULL);
    for (size_t i = 0; i < n; ++i) {
        if (i > 0u) assert(freqs[i] > freqs[i - 1u]);
        assert(liuqin_wifi_channel_number(freqs[i]) > 0u);
        const uint32_t fl = liuqin_wifi_channel_flags(freqs[i], NW_BW_20);
        assert((fl & (LIUQIN_APPLE80211_C_FLAG_2GHZ | LIUQIN_APPLE80211_C_FLAG_5GHZ)) != 0u);
    }
}

static void test_caps_and_scan_parser(void)
{
    uint8_t caps[LIUQIN_WIFI_CAPS_BYTES];
    liuqin_wifi_caps_fill(caps);
    assert(!bit_set(caps, 0u)); /* WEP disabled */
    assert(bit_set(caps, LIUQIN_WIFI_CAP_TKIP));
    assert(bit_set(caps, LIUQIN_WIFI_CAP_WPA1));
    assert(bit_set(caps, LIUQIN_WIFI_CAP_NAMED_SCAN));
    assert(bit_set(caps, LIUQIN_WIFI_CAP_SCAN_DONE_EVENT));
    assert(bit_set(caps, LIUQIN_WIFI_CAP_MFP_CAPABLE));
    assert(bit_set(caps, LIUQIN_WIFI_CAP_MFP_REQUIRED));
    assert(bit_set(caps, LIUQIN_WIFI_CAP_SAE));
    assert(bit_set(caps, LIUQIN_WIFI_CAP_SAE_SHA256));
    assert(!bit_set(caps, 77u));

    uint8_t req[LIUQIN_WIFI_SCAN_MULTIPLE_BYTES];
    struct liuqin_wifi_scan_multiple parsed;
    memset(req, 0, sizeof req);

    /* Reject NULL, short buffer, count > 10, SSID length > 32. */
    assert(liuqin_wifi_scan_multiple_parse(NULL, sizeof req, &parsed) == -1);
    assert(liuqin_wifi_scan_multiple_parse(req, LIUQIN_WIFI_SCAN_TYPE, &parsed) == -1);
    put_u32(req + LIUQIN_WIFI_SCAN_SSID_COUNT, 11u);
    assert(liuqin_wifi_scan_multiple_parse(req, sizeof req, &parsed) == -1);
    put_u32(req + LIUQIN_WIFI_SCAN_SSID_COUNT, 1u);
    put_u32(req + LIUQIN_WIFI_SCAN_SSIDS + 4u, 33u);
    assert(liuqin_wifi_scan_multiple_parse(req, sizeof req, &parsed) == -1);

    /* Single hidden SSID target. */
    memset(req, 0, sizeof req);
    put_u32(req + LIUQIN_WIFI_SCAN_SSID_COUNT, 1u);
    put_u32(req + LIUQIN_WIFI_SCAN_SSIDS + 4u, 9u);
    memcpy(req + LIUQIN_WIFI_SCAN_SSIDS + 8u, "LiuqinNet", 9u);
    put_u32(req + LIUQIN_WIFI_SCAN_TYPE, LIUQIN_WIFI_SCAN_TYPE_CACHED);
    assert(liuqin_wifi_scan_multiple_parse(req, sizeof req, &parsed) == 0);
    assert(parsed.named == 1u && parsed.wildcard == 0u && parsed.scan_type == LIUQIN_WIFI_SCAN_TYPE_CACHED);
    const uint8_t *target = NULL;
    uint32_t tlen = 0u;
    liuqin_wifi_scan_multiple_target(&parsed, &target, &tlen);
    assert(target != NULL && tlen == 9u && memcmp(target, "LiuqinNet", 9u) == 0);

    /* Named + wildcard falls back to broad scan (target == NULL). */
    put_u32(req + LIUQIN_WIFI_SCAN_SSID_COUNT, 2u);
    put_u32(req + LIUQIN_WIFI_SCAN_SSIDS + LIUQIN_WIFI_SCAN_SSID_ENTRY + 4u, 0u);
    assert(liuqin_wifi_scan_multiple_parse(req, sizeof req, &parsed) == 0);
    assert(parsed.named == 1u && parsed.wildcard == 1u);
    liuqin_wifi_scan_multiple_target(&parsed, &target, &tlen);
    assert(target == NULL && tlen == 0u);

    /* Channel list extraction: dedup, 2.4/5 GHz mapping, 6 GHz filtering, overflow guard. */
    uint32_t mhz[LIUQIN_WIFI_SCAN_FREQUENCIES];
    put_u32(req + LIUQIN_WIFI_SCAN_MULTIPLE_CHANNEL_COUNT, 6u);
    const uint32_t entries[6][2] = {
        { 1u,   LIUQIN_WIFI_CHANNEL_2GHZ },       /* 2412 */
        { 14u,  LIUQIN_WIFI_CHANNEL_2GHZ },       /* 2484 */
        { 1u,   LIUQIN_WIFI_CHANNEL_2GHZ },       /* dup 2412 */
        { 36u,  LIUQIN_WIFI_CHANNEL_5GHZ },       /* 5180 */
        { 149u, LIUQIN_WIFI_CHANNEL_5GHZ },       /* 5745 */
        { 5u,   LIUQIN_APPLE80211_C_FLAG_6GHZ },  /* filtered out */
    };
    for (uint32_t i = 0; i < 6u; ++i) {
        uint8_t *e = req + LIUQIN_WIFI_SCAN_MULTIPLE_CHANNELS + i * LIUQIN_WIFI_SCAN_CHANNEL_ENTRY;
        put_u32(e + 0u, 1u);
        put_u32(e + 4u, entries[i][0]);
        put_u32(e + 8u, entries[i][1]);
    }
    const uint32_t got = liuqin_wifi_scan_frequencies(
        req, sizeof req, LIUQIN_WIFI_SCAN_MULTIPLE_CHANNEL_COUNT, LIUQIN_WIFI_SCAN_MULTIPLE_CHANNELS, mhz);
    assert(got == 4u);
    assert(mhz[0] == 2412u && mhz[1] == 2484u && mhz[2] == 5180u && mhz[3] == 5745u);

    /* >64 unique frequencies returns 0 (fall back to all-channel scan). */
    put_u32(req + LIUQIN_WIFI_SCAN_MULTIPLE_CHANNEL_COUNT, 65u);
    for (uint32_t i = 0; i < 65u; ++i) {
        uint8_t *e = req + LIUQIN_WIFI_SCAN_MULTIPLE_CHANNELS + i * LIUQIN_WIFI_SCAN_CHANNEL_ENTRY;
        put_u32(e + 4u, 36u + i);
        put_u32(e + 8u, LIUQIN_WIFI_CHANNEL_5GHZ);
    }
    assert(liuqin_wifi_scan_frequencies(
        req, sizeof req, LIUQIN_WIFI_SCAN_MULTIPLE_CHANNEL_COUNT, LIUQIN_WIFI_SCAN_MULTIPLE_CHANNELS, mhz) == 0u);
    /* Short buffer fails closed. */
    assert(liuqin_wifi_scan_frequencies(
        req, LIUQIN_WIFI_SCAN_MULTIPLE_CHANNELS + 12u,
        LIUQIN_WIFI_SCAN_MULTIPLE_CHANNEL_COUNT, LIUQIN_WIFI_SCAN_MULTIPLE_CHANNELS, mhz) == 0u);
}

static void test_scan_policy(void)
{
    assert(!liuqin_wifi_held_stale(LIUQIN_WIFI_HELD_MS));
    assert(liuqin_wifi_held_stale(LIUQIN_WIFI_HELD_MS + 1u));

    struct liuqin_wifi_air air;
    memset(&air, 0, sizeof air);
    const uint32_t ch_pair[2] = { 5180u, 5200u };
    const uint32_t ch_one[1] = { 5180u };
    const uint32_t ch_new[2] = { 5180u, 5745u };

    /* Disconnected or empty cache always scans on air. */
    assert(liuqin_wifi_scan_on_air(&air, LiuqinWifiLinkNone, 0u, true, NULL, 0u, 1000u));
    assert(liuqin_wifi_scan_on_air(&air, LiuqinWifiLinkUp, 0u, false, NULL, 0u, 1000u));

    /* Joining or fresh link (<15 s) suppresses off-channel scans to protect 4-way handshake & DHCP. */
    assert(!liuqin_wifi_scan_on_air(&air, LiuqinWifiLinkJoining, 0u, true, NULL, 0u, 1000u));
    assert(!liuqin_wifi_scan_on_air(&air, LiuqinWifiLinkUp, LIUQIN_WIFI_LINK_SETTLE_MS - 1u, true, NULL, 0u, 16000u));
    assert(liuqin_wifi_scan_on_air(&air, LiuqinWifiLinkUp, LIUQIN_WIFI_LINK_SETTLE_MS, true, NULL, 0u, 16000u));

    /* Full-band scan cooldown: 20 s. */
    liuqin_wifi_air_mark(&air, NULL, 0u, 20000u);
    assert(!liuqin_wifi_scan_on_air(&air, LiuqinWifiLinkUp, 30000u, true, NULL, 0u, 39999u));
    assert(!liuqin_wifi_scan_on_air(&air, LiuqinWifiLinkUp, 30000u, true, ch_one, 1u, 39999u));
    assert(liuqin_wifi_scan_on_air(&air, LiuqinWifiLinkUp, 30000u, true, NULL, 0u, 40000u));

    /* Per-channel cooldown & LRU eviction across >64 channels. */
    liuqin_wifi_air_mark(&air, ch_pair, 2u, 50000u);
    assert(!liuqin_wifi_scan_on_air(&air, LiuqinWifiLinkUp, 30000u, true, ch_one, 1u, 69999u));
    assert(liuqin_wifi_scan_on_air(&air, LiuqinWifiLinkUp, 30000u, true, ch_new, 2u, 69999u));
    assert(liuqin_wifi_scan_on_air(&air, LiuqinWifiLinkUp, 30000u, true, ch_one, 1u, 70000u));

    for (uint32_t i = 0; i < 80u; ++i) {
        const uint32_t f = 5180u + i * 5u;
        liuqin_wifi_air_mark(&air, &f, 1u, 80000u + i * 10u);
    }
    const uint32_t newest = 5180u + 79u * 5u;
    assert(!liuqin_wifi_scan_on_air(&air, LiuqinWifiLinkUp, 30000u, true, &newest, 1u, 81000u));
}

static void test_scan_result_stamping(void)
{
    assert(liuqin_wifi_scan_timestamp(5000000000ULL, 1200u) == 3800000000ULL);
    assert(liuqin_wifi_scan_timestamp(500000000ULL, 1200u) == 0ULL);

    assert(liuqin_wifi_scan_elements_room(0u) == 0u);
    assert(liuqin_wifi_scan_elements_room(LIUQIN_WIFI_SCAN_ELEMENTS) == 0u);
    assert(liuqin_wifi_scan_elements_room(0x100u) == 0x100u - LIUQIN_WIFI_SCAN_ELEMENTS);
    assert(liuqin_wifi_scan_elements_room(LIUQIN_WIFI_SCAN_RESULT_BYTES) == LIUQIN_WIFI_SCAN_ELEMENTS_BYTES);
    assert(liuqin_wifi_scan_elements_room(0x4000u) == LIUQIN_WIFI_SCAN_ELEMENTS_BYTES);

    struct liuqin_wifi_scan_result r;
    memset(&r, 0, sizeof r);
    uint8_t ie[2200];
    for (size_t i = 0; i < sizeof ie; ++i) ie[i] = (uint8_t)(i & 0xffu);

    /* Full 26C5035r request clamps IE payload cleanly to 2048 bytes without touching unused3/timestamp. */
    liuqin_wifi_scan_result_stamp(&r, ie, sizeof ie, 250u, 10000000000ULL, LIUQIN_WIFI_SCAN_RESULT_BYTES);
    assert(r.age_ms == 250u);
    assert(r.timestamp == 9750000000ULL);
    assert(r.elements_length == LIUQIN_WIFI_SCAN_ELEMENTS_BYTES);
    assert(memcmp(r.elements, ie, LIUQIN_WIFI_SCAN_ELEMENTS_BYTES) == 0);
    assert(r.unused3[0] == 0u);

    /* Short caller buffer truncates IE cleanly. */
    memset(&r, 0, sizeof r);
    liuqin_wifi_scan_result_stamp(&r, ie, 300u, 50u, 100000000ULL, 0x100u);
    assert(r.elements_length == 0x100u - LIUQIN_WIFI_SCAN_ELEMENTS);
    assert(memcmp(r.elements, ie, r.elements_length) == 0);
    assert(r.elements[r.elements_length] == 0u);

    /* NULL elements with non-zero length does not crash. */
    memset(&r, 0, sizeof r);
    liuqin_wifi_scan_result_stamp(&r, NULL, 16u, 0u, 1000ULL, LIUQIN_WIFI_SCAN_RESULT_BYTES);
    assert(r.elements_length == 16u && r.timestamp == 1000ULL);
}

int main(void)
{
    test_link_and_channels();
    test_caps_and_scan_parser();
    test_scan_policy();
    test_scan_result_stamping();
    puts("PASS: WCN6855 Apple80211 26C5035r link/caps/scan-multi/policy/scan-result layout & bounds");
    return 0;
}
'''


def main() -> int:
    with tempfile.TemporaryDirectory(prefix='liuqin-wifi-test-') as tmp:
        root = Path(tmp)
        (root / 'nw_abi.h').write_text(NW_ABI_STUB, encoding='utf-8')
        src = root / 'test_wifi.c'
        exe = root / 'test_wifi'
        src.write_text(TEST_SRC, encoding='utf-8')
        subprocess.run(
            [
                'cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', '-g',
                f'-I{root}', f'-I{WIFI_DIR}',
                str(src),
                '-o', str(exe),
            ],
            check=True,
        )
        subprocess.run([str(exe)], check=True)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
