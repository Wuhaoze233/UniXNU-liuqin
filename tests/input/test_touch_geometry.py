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

static void test_smart_pen_2() {
    uint8_t frame[kLiuqinTouchFrameBytes] = {};
    LiuqinPenSample pen = {};

    // format_id == 0xff (pen absent) or short buffer -> false.
    frame[kLiuqinTouchPointBytes] = 0xffu;
    assert(!liuqinDecodePenFrame(frame, sizeof frame, pen));
    assert(!liuqinDecodePenFrame(frame, kLiuqinTouchPointBytes, pen));

    // Active stroke at landscape (1440, 900) <-> px=(1799-900)*10=8990, py=14400.
    // Pressure=2048, portrait tiltX=+25, portrait tiltY=-30, hover=1, btn1+btn2=3, battery=87%.
    uint8_t *p = frame + kLiuqinTouchPointBytes;
    p[0] = 0x01u;
    p[1] = static_cast<uint8_t>(8990u >> 8);
    p[2] = static_cast<uint8_t>(8990u & 0xffu);
    p[3] = static_cast<uint8_t>(14400u >> 8);
    p[4] = static_cast<uint8_t>(14400u & 0xffu);
    p[5] = static_cast<uint8_t>(2048u >> 8);
    p[6] = static_cast<uint8_t>(2048u & 0xffu);
    p[7] = static_cast<uint8_t>(static_cast<int8_t>(25));
    p[8] = static_cast<uint8_t>(static_cast<int8_t>(-30));
    p[9] = 0u; p[10] = 1u;
    p[11] = 0x03u;
    p[12] = 87u;
    assert(liuqinDecodePenFrame(frame, sizeof frame, pen));
    assert(pen.inRange && pen.tipDown);
    assert(pen.x == 1440u && pen.y == 900u && pen.pressure == 2048u);
    assert(pen.tiltX == -30 && pen.tiltY == -25);
    assert(pen.buttons == 0x03u && pen.battery == 87u);

    uint8_t hid[kLiuqinPenReportBytes] = {};
    liuqinBuildPenHidReport(pen, hid);
    assert(hid[0] == kLiuqinPenReportId);
    assert(hid[1] == 0x0fu); // Tip | Barrel | Eraser | InRange
    assert((static_cast<uint16_t>(hid[2]) | (static_cast<uint16_t>(hid[3]) << 8)) == 1440u);
    assert((static_cast<uint16_t>(hid[4]) | (static_cast<uint16_t>(hid[5]) << 8)) == 900u);
    assert((static_cast<uint16_t>(hid[6]) | (static_cast<uint16_t>(hid[7]) << 8)) == 2048u);
    assert(static_cast<int8_t>(hid[8]) == -30 && static_cast<int8_t>(hid[9]) == -25);

    // Hover-only (pressure=0, distance=1) + excessive tilt/pressure clamping.
    p[5] = 0u; p[6] = 0u;
    p[7] = static_cast<uint8_t>(static_cast<int8_t>(-90));
    p[8] = static_cast<uint8_t>(static_cast<int8_t>(90));
    p[10] = 1u;
    p[11] = 0x01u;
    assert(liuqinDecodePenFrame(frame, sizeof frame, pen));
    assert(pen.inRange && !pen.tipDown && pen.pressure == 0u);
    assert(pen.tiltX == 60 && pen.tiltY == 60);
    liuqinBuildPenHidReport(pen, hid);
    assert(hid[1] == 0x0au); // Barrel | InRange (no Tip)

    // Out-of-range report clears flags, pressure, and tilt.
    LiuqinPenSample lifted = {};
    lifted.x = 1440u; lifted.y = 900u; lifted.pressure = 500u; lifted.tiltX = 10; lifted.inRange = false;
    liuqinBuildPenHidReport(lifted, hid);
    assert(hid[0] == kLiuqinPenReportId && hid[1] == 0u && hid[6] == 0u && hid[7] == 0u && hid[8] == 0u && hid[9] == 0u);
}

int main() {
    test_firmware_selection();
    test_coordinate_transform();
    test_smart_pen_2();
    std::puts("PASS: NT36532 CSOT/Tianma dual-panel selection + 10-point landscape + Xiaomi Smart Pen 2 HID");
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
