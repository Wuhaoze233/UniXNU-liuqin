#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile and run C11 ASAN/UBSAN host tests for persistent Bluetooth BD_ADDR resolution."""
from __future__ import annotations

from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
BT_DIR = ROOT / 'drivers/soc/bluetooth/wcn6855'

TEST_SRC = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "LiuqinBluetoothAddress.h"

static void test_mac_validation_and_parsing(void)
{
    const uint8_t zero[6] = {0, 0, 0, 0, 0, 0};
    const uint8_t bcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    const uint8_t mcast[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t valid[6] = {0x44, 0x23, 0x7c, 0x12, 0x34, 0x56};
    assert(!liuqin_bt_addr_valid(NULL));
    assert(!liuqin_bt_addr_valid(zero));
    assert(!liuqin_bt_addr_valid(bcast));
    assert(!liuqin_bt_addr_valid(mcast));
    assert(liuqin_bt_addr_valid(valid));

    uint8_t out[6] = {0};
    /* Raw 6-byte factory binary */
    assert(liuqin_bt_parse_mac_blob(valid, sizeof valid, out));
    assert(memcmp(out, valid, 6) == 0);
    assert(!liuqin_bt_parse_mac_blob(mcast, sizeof mcast, out));

    /* Colon-separated ASCII */
    const char *colon = "44:23:7C:12:34:56\n";
    assert(liuqin_bt_parse_mac_blob((const uint8_t *)colon, strlen(colon), out));
    assert(memcmp(out, valid, 6) == 0);

    /* Qualcomm wlan_mac.bin / bt_mac.bin key=value format */
    const char *kv = "Intf0MacAddress=44237c123456\nEND\n";
    assert(liuqin_bt_parse_mac_blob((const uint8_t *)kv, strlen(kv), out));
    assert(memcmp(out, valid, 6) == 0);

    /* Reject truncated / garbage / multicast ASCII */
    const char *short_str = "44:23:7C:12:34";
    assert(!liuqin_bt_parse_mac_blob((const uint8_t *)short_str, strlen(short_str), out));
    const char *mcast_str = "Intf0MacAddress=011122334455\n";
    assert(!liuqin_bt_parse_mac_blob((const uint8_t *)mcast_str, strlen(mcast_str), out));
}

static void test_wifi_plus_one_and_hw_id_determinism(void)
{
    const uint8_t wifi[6] = {0x44, 0x23, 0x7c, 0x00, 0x00, 0xff};
    uint8_t bt[6] = {0};
    assert(liuqin_bt_derive_from_wifi_mac(wifi, bt));
    const uint8_t expected_bt[6] = {0x44, 0x23, 0x7c, 0x00, 0x01, 0x00};
    assert(memcmp(bt, expected_bt, 6) == 0);

    /* NIC rollover avoids 0x000000 and 0xffffff */
    const uint8_t wifi_max[6] = {0x44, 0x23, 0x7c, 0xff, 0xff, 0xff};
    assert(liuqin_bt_derive_from_wifi_mac(wifi_max, bt));
    assert(bt[3] == 0x00u && bt[4] == 0x00u && bt[5] == 0x01u);

    /* Immutable chip ID produces identical locally-administered unicast BD_ADDR every boot */
    const uint8_t chip_a[8] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    const uint8_t chip_b[8] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x89};
    const uint8_t zero8[8] = {0};
    uint8_t a1[6], a2[6], b1[6];
    assert(!liuqin_bt_derive_from_hw_id(zero8, sizeof zero8, a1));
    assert(!liuqin_bt_derive_from_hw_id(NULL, 8, a1));
    assert(liuqin_bt_derive_from_hw_id(chip_a, sizeof chip_a, a1));
    assert(liuqin_bt_derive_from_hw_id(chip_a, sizeof chip_a, a2));
    assert(liuqin_bt_derive_from_hw_id(chip_b, sizeof chip_b, b1));
    assert(memcmp(a1, a2, 6) == 0);
    assert(memcmp(a1, b1, 6) != 0);
    assert((a1[0] & 0x03u) == 0x02u); /* locally administered unicast */
    assert(liuqin_bt_addr_valid(a1));

    uint8_t fb[6] = {0};
    liuqin_bt_fallback_addr(fb);
    assert(liuqin_bt_addr_valid(fb) && (fb[0] & 0x03u) == 0x02u);
}

int main(void)
{
    test_mac_validation_and_parsing();
    test_wifi_plus_one_and_hw_id_determinism();
    puts("PASS: WCN6855 persistent Bluetooth BD_ADDR parsing, Wi-Fi+1 derivation, and HW-ID determinism");
    return 0;
}
'''


def main() -> int:
    with tempfile.TemporaryDirectory(prefix='liuqin-bt-test-') as tmp:
        root = Path(tmp)
        src = root / 'test_bt_addr.c'
        exe = root / 'test_bt_addr'
        src.write_text(TEST_SRC, encoding='utf-8')
        subprocess.run(
            [
                'cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', '-g',
                f'-I{BT_DIR}',
                str(src),
                '-o', str(exe),
            ],
            check=True,
        )
        subprocess.run([str(exe)], check=True)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
