#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile and execute C++17 ASAN/UBSAN host tests for LiuqinTouchPanel.h."""
from __future__ import annotations

from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
INPUT_DIR = ROOT / 'drivers/board/liuqin/input'

TEST_SRC = r'''
#include <cassert>
#include <cstdio>
#include <cstring>

#include "LiuqinTouchPanel.h"

static void put_contact(uint8_t *buf, unsigned slot, uint8_t id, uint8_t state,
                        uint16_t px, uint16_t py, uint8_t pressure) {
    uint8_t *p = buf + 6u * slot;
    p[0] = static_cast<uint8_t>((id << 3) | (state & 7u));
    p[1] = static_cast<uint8_t>(px >> 8);
    p[2] = static_cast<uint8_t>(px & 0xffu);
    p[3] = static_cast<uint8_t>(py >> 8);
    p[4] = static_cast<uint8_t>(py & 0xffu);
    p[5] = pressure;
}

static void test_firmware_selection() {
    const uint8_t defFw[4] = {1, 2, 3, 4};
    const uint8_t csotFw[4] = {0x59, 0x73, 0, 0};
    const uint8_t tmFw[4] = {0x59, 0x74, 0, 0};

    // Dual-firmware image: touch-fw=0/absent -> CSOT, touch-fw=1 -> Tianma.
    const LiuqinTouchFirmwareTable dual = {defFw, sizeof defFw, csotFw, sizeof csotFw, tmFw, sizeof tmFw};
    auto c0 = liuqinSelectTouchFirmware(0, false, dual);
    assert(c0.bytes == csotFw && c0.panel == LiuqinTouchPanel::Csot);
    auto c1 = liuqinSelectTouchFirmware(0, true, dual);
    assert(c1.bytes == csotFw && c1.panel == LiuqinTouchPanel::Csot);
    auto c2 = liuqinSelectTouchFirmware(1, true, dual);
    assert(c2.bytes == tmFw && c2.panel == LiuqinTouchPanel::Tianma);

    // Single-firmware image fallback when weak CSOT/Tianma symbols are unlinked.
    const LiuqinTouchFirmwareTable single = {defFw, sizeof defFw, nullptr, 0, nullptr, 0};
    auto s0 = liuqinSelectTouchFirmware(0, false, single);
    assert(s0.bytes == defFw && s0.panel == LiuqinTouchPanel::Default);
    auto s1 = liuqinSelectTouchFirmware(1, true, single);
    assert(s1.bytes == defFw && s1.panel == LiuqinTouchPanel::Default);
}

static void test_coordinate_transform() {
    uint8_t raw[65] = {};
    LiuqinTouchContact out[kLiuqinTouchMaxContacts];

    // All 4 screen corners + out-of-range + lifted contact filtering.
    // Landscape (0, 0) top-left <-> physical px=17990, py=0.
    put_contact(raw, 0, 1, 1, 17990, 0, 42);
    // Landscape (2879, 1799) bottom-right <-> physical px=0, py=28790.
    put_contact(raw, 1, 2, 2, 0, 28790, 88);
    // Lifted contact (state=3) -> ignored.
    put_contact(raw, 2, 3, 3, 9000, 14400, 10);
    // Out-of-bounds px=18000 -> ignored.
    put_contact(raw, 3, 4, 1, 18000, 1000, 10);
    // Invalid ID=0 -> ignored.
    put_contact(raw, 4, 0, 1, 5000, 5000, 10);
    // Center contact: logical (1440, 900) <-> px=(1799-900)*10=8990, py=14400.
    put_contact(raw, 5, 5, 2, 8990, 14400, 64);

    const unsigned n = liuqinDecodeTouchFrame(raw, out);
    assert(n == 3u);
    assert(out[0].active && out[0].id == 1 && out[0].x == 0 && out[0].y == 0 && out[0].pressure == 42);
    assert(out[1].active && out[1].id == 2 && out[1].x == 2879 && out[1].y == 1799 && out[1].pressure == 88);
    assert(out[2].active && out[2].id == 5 && out[2].x == 1440 && out[2].y == 900 && out[2].pressure == 64);
    assert(!out[3].active);
}

int main() {
    test_firmware_selection();
    test_coordinate_transform();
    std::puts("PASS: NT36532 CSOT/Tianma dual-panel selection + 10-point landscape transform");
    return 0;
}
'''


def main() -> int:
    with tempfile.TemporaryDirectory(prefix='liuqin-touch-test-') as tmp:
        root = Path(tmp)
        src = root / 'test_touch.cpp'
        exe = root / 'test_touch'
        src.write_text(TEST_SRC, encoding='utf-8')
        subprocess.run(
            [
                'c++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', '-g',
                f'-I{INPUT_DIR}',
                str(src),
                '-o', str(exe),
            ],
            check=True,
        )
        subprocess.run([str(exe)], check=True)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
