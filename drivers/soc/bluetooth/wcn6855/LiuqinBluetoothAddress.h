/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure-C persistent Bluetooth BD_ADDR resolution for Xiaomi Pad 6 Pro (liuqin, WCN6855).
 *
 * macOS bluetoothd indexes every paired peripheral (keyboards, mice, headphones) and
 * BLE IRK/LTK bond against the host controller's BD_ADDR. Hashing volatile /chosen/random-seed
 * rotates the address every boot and breaks pairing persistence; this helper instead resolves
 * a permanent address in strict priority order:
 *   1. Factory bt_mac.bin / bd_addr.bin (raw 6-byte or ASCII hex / key=value)
 *   2. Factory wlan_mac.bin incremented by +1 (unicast non-zero fallback)
 *   3. Domain-separated FNV-1a-64 hash of immutable hardware identity (/chosen/unique-chip-id,
 *      /chosen/machine-signature, or serial-number)
 *   4. Stable board-scoped fallback constant (never random-seed).
 */
#ifndef LIUQIN_BLUETOOTH_ADDRESS_H
#define LIUQIN_BLUETOOTH_ADDRESS_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#ifndef __cplusplus
#include <stdbool.h>
#endif

static inline int liuqin_bt_hexval(uint8_t c)
{
    if (c >= '0' && c <= '9') return (int)(c - '0');
    if (c >= 'a' && c <= 'f') return (int)(c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return (int)(c - 'A' + 10);
    return -1;
}

static inline bool liuqin_bt_addr_valid(const uint8_t addr[6])
{
    if (!addr) return false;
    uint8_t or_all = 0u;
    uint8_t and_all = 0xffu;
    for (unsigned i = 0; i < 6u; ++i) {
        or_all |= addr[i];
        and_all &= addr[i];
    }
    if (or_all == 0u || and_all == 0xffu) return false;
    /* Reject multicast addresses (LSB of MSB byte set). */
    if ((addr[0] & 0x01u) != 0u) return false;
    return true;
}

/* Parse a 6-byte MAC address from either:
 *   - raw 6-byte binary buffer (not ASCII hex), or
 *   - ASCII text such as "AA:BB:CC:DD:EE:FF", "aabbccddeeff", or "Intf0MacAddress=001122334455". */
static inline bool liuqin_bt_parse_mac_blob(const uint8_t *blob, size_t len, uint8_t out[6])
{
    if (!blob || !out || len < 6u) return false;
    if (len == 6u) {
        if (liuqin_bt_addr_valid(blob)) {
            memcpy(out, blob, 6u);
            return true;
        }
        return false;
    }
    /* Prefer substring after '=' if present (Qualcomm wlan_mac.bin / bt_mac.bin style). */
    size_t start = 0u;
    for (size_t i = 0; i < len; ++i) {
        if (blob[i] == '=') {
            start = i + 1u;
            break;
        }
    }
    uint8_t parsed[6] = {0};
    unsigned nibbles = 0u;
    for (size_t i = start; i < len && nibbles < 12u; ++i) {
        const uint8_t ch = blob[i];
        if (ch == ':' || ch == '-' || ch == ' ' || ch == '\t') continue;
        const int v = liuqin_bt_hexval(ch);
        if (v < 0) {
            if (nibbles > 0u) break;
            continue;
        }
        parsed[nibbles / 2u] = (uint8_t)((nibbles & 1u) ? ((parsed[nibbles / 2u] << 4) | (uint8_t)v) : (uint8_t)v);
        ++nibbles;
    }
    if (nibbles != 12u || !liuqin_bt_addr_valid(parsed)) return false;
    memcpy(out, parsed, 6u);
    return true;
}

/* Derive Bluetooth BD_ADDR from factory Wi-Fi MAC by incrementing the 24-bit NIC suffix by +1. */
static inline bool liuqin_bt_derive_from_wifi_mac(const uint8_t wifi_mac[6], uint8_t out[6])
{
    if (!wifi_mac || !out || !liuqin_bt_addr_valid(wifi_mac)) return false;
    memcpy(out, wifi_mac, 6u);
    uint32_t nic = ((uint32_t)out[3] << 16) | ((uint32_t)out[4] << 8) | (uint32_t)out[5];
    nic = (nic + 1u) & 0xffffffu;
    if (nic == 0u || nic == 0xffffffu) nic = 1u;
    out[3] = (uint8_t)(nic >> 16);
    out[4] = (uint8_t)(nic >> 8);
    out[5] = (uint8_t)nic;
    return liuqin_bt_addr_valid(out);
}

/* Derive a permanent locally-administered unicast BD_ADDR from immutable hardware identity
 * (e.g., /chosen/unique-chip-id or /chosen/machine-signature). Returns false if seed is empty/zero. */
static inline bool liuqin_bt_derive_from_hw_id(const uint8_t *seed, size_t len, uint8_t out[6])
{
    if (!seed || !out || len == 0u) return false;
    uint8_t nonzero = 0u;
    for (size_t i = 0; i < len; ++i) nonzero |= seed[i];
    if (!nonzero) return false;

    static const char domain[] = "liuqin-bluetooth-bdaddr";
    uint64_t hash = 0xcbf29ce484222325ULL;
    for (size_t i = 0; i < sizeof(domain) - 1u; ++i) {
        hash = (hash ^ (uint8_t)domain[i]) * 0x100000001b3ULL;
    }
    for (size_t i = 0; i < len; ++i) {
        hash = (hash ^ seed[i]) * 0x100000001b3ULL;
    }
    for (unsigned i = 0; i < 6u; ++i) {
        out[i] = (uint8_t)(hash >> (i * 8u));
    }
    /* Locally administered, unicast (bit 1 = 1, bit 0 = 0). */
    out[0] = (uint8_t)((out[0] & 0xfeu) | 0x02u);
    if (!liuqin_bt_addr_valid(out)) {
        out[5] ^= 0x5au;
    }
    return true;
}

static inline void liuqin_bt_fallback_addr(uint8_t out[6])
{
    /* Deterministic locally-administered unicast fallback for liuqin (never random-seed). */
    static const uint8_t kFallback[6] = { 0x02u, 0x4cu, 0x51u, 0x42u, 0x54u, 0x01u };
    memcpy(out, kFallback, 6u);
}

#endif
