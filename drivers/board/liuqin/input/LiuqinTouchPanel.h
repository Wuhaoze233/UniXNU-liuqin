// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++ helpers for Xiaomi Pad 6 Pro (liuqin) NT36532 dual-panel (CSOT / Tianma)
// firmware selection and 10-point landscape coordinate decoding.
#pragma once

#include <stddef.h>
#include <stdint.h>

enum class LiuqinTouchPanel : uint8_t {
    Default = 0,
    Csot = 1,    // m81_42_02_0b (PID 0x5973), boot-arg touch-fw=0
    Tianma = 2,  // m81_36_02_0a (PID 0x5974), boot-arg touch-fw=1
};

struct LiuqinTouchFirmwareTable {
    const uint8_t *defaultBytes;
    uint64_t defaultSize;
    const uint8_t *csotBytes;
    uint64_t csotSize;
    const uint8_t *tmBytes;
    uint64_t tmSize;
};

struct LiuqinTouchFirmwareChoice {
    const uint8_t *bytes;
    uint64_t size;
    LiuqinTouchPanel panel;
    const char *name;
};

struct LiuqinTouchContact {
    uint8_t id;
    uint16_t x;        // logical landscape X in [0, 2879]
    uint16_t y;        // logical landscape Y in [0, 1799]
    uint8_t pressure;
    bool active;
};

struct LiuqinPenSample {
    uint16_t x;        // logical landscape X in [0, 2879]
    uint16_t y;        // logical landscape Y in [0, 1799]
    uint16_t pressure; // 0..4095
    int8_t tiltX;      // landscape X tilt in [-60, +60] degrees
    int8_t tiltY;      // landscape Y tilt in [-60, +60] degrees
    uint8_t buttons;   // bit 0 = primary barrel, bit 1 = secondary/eraser
    uint8_t battery;   // 0..100
    bool tipDown;      // pressure > 0
    bool inRange;      // hovering (distance > 0) or tipDown
};

inline constexpr uint32_t kLiuqinTouchRawMaxX = 18000u;
inline constexpr uint32_t kLiuqinTouchRawMaxY = 28800u;
inline constexpr uint16_t kLiuqinTouchLogicalMaxX = 2879u;
inline constexpr uint16_t kLiuqinTouchLogicalMaxY = 1799u;
inline constexpr unsigned kLiuqinTouchMaxContacts = 10u;
inline constexpr size_t kLiuqinTouchPointBytes = 65u;
inline constexpr size_t kLiuqinPenDataBytes = 14u;
inline constexpr size_t kLiuqinTouchFrameBytes = kLiuqinTouchPointBytes + kLiuqinPenDataBytes;
inline constexpr uint16_t kLiuqinPenPressureMax = 4095u;
inline constexpr int8_t kLiuqinPenTiltMax = 60;
inline constexpr uint8_t kLiuqinPenReportId = 0x1cu;
inline constexpr size_t kLiuqinPenReportBytes = 10u;

inline LiuqinTouchFirmwareChoice liuqinSelectTouchFirmware(
    uint32_t bootArgFw,
    bool hasBootArg,
    const LiuqinTouchFirmwareTable &tbl
) {
    if (hasBootArg && bootArgFw == 1u) {
        if (tbl.tmBytes && tbl.tmSize > 0) {
            return {tbl.tmBytes, tbl.tmSize, LiuqinTouchPanel::Tianma, "tianma(0x5974)"};
        }
        return {tbl.defaultBytes, tbl.defaultSize, LiuqinTouchPanel::Default, "tianma-fallback(default)"};
    }
    if (tbl.csotBytes && tbl.csotSize > 0) {
        return {tbl.csotBytes, tbl.csotSize, LiuqinTouchPanel::Csot, "csot(0x5973)"};
    }
    return {tbl.defaultBytes, tbl.defaultSize, LiuqinTouchPanel::Default, "default(csot)"};
}

// Decodes up to 10 contacts from an NT36532 65-byte event buffer and inverts
// NativeLegacyDisplay's landscape-to-portrait panel copy:
//   physical row (py) = logical X * 10
//   physical col (px) = (1799 - logical Y) * 10
inline unsigned liuqinDecodeTouchFrame(const uint8_t data[kLiuqinTouchPointBytes], LiuqinTouchContact out[kLiuqinTouchMaxContacts]) {
    unsigned count = 0;
    for (unsigned i = 0; i < kLiuqinTouchMaxContacts; ++i) {
        out[i] = {0, 0, 0, 0, false};
        const uint8_t *p = data + 6u * i;
        const unsigned id = static_cast<unsigned>(p[0] >> 3);
        const unsigned state = static_cast<unsigned>(p[0] & 7u);
        if (!id || id > kLiuqinTouchMaxContacts || (state != 1u && state != 2u)) continue;
        const uint32_t px = (static_cast<uint32_t>(p[1]) << 8) | p[2];
        const uint32_t py = (static_cast<uint32_t>(p[3]) << 8) | p[4];
        if (px >= kLiuqinTouchRawMaxX || py >= kLiuqinTouchRawMaxY) continue;
        out[count].id = static_cast<uint8_t>(id);
        out[count].x = static_cast<uint16_t>(py / 10u);
        out[count].y = static_cast<uint16_t>(kLiuqinTouchLogicalMaxY - (px / 10u));
        out[count].pressure = p[5];
        out[count].active = true;
        ++count;
    }
    return count;
}

inline int8_t liuqinClampTilt(int32_t deg) {
    if (deg < -static_cast<int32_t>(kLiuqinPenTiltMax)) return -kLiuqinPenTiltMax;
    if (deg > static_cast<int32_t>(kLiuqinPenTiltMax)) return kLiuqinPenTiltMax;
    return static_cast<int8_t>(deg);
}

// Decodes Xiaomi Smart Pen 2 data from NT36532 event buffer bytes [65..77]
// (corresponding to Linux nt36xxx.c point_data[66..78] after nvt_read strips dummy byte 0).
inline bool liuqinDecodePenFrame(
    const uint8_t *data,
    size_t len,
    LiuqinPenSample &out,
    uint32_t coordScale = 10u
) {
    out = {};
    if (!data || len < kLiuqinTouchPointBytes + 13u || coordScale == 0u) return false;
    const uint8_t *pen = data + kLiuqinTouchPointBytes;
    const uint8_t formatId = pen[0];
    if (formatId != 0x01u) return false;

    const uint32_t rawPx = (static_cast<uint32_t>(pen[1]) << 8) | pen[2];
    const uint32_t rawPy = (static_cast<uint32_t>(pen[3]) << 8) | pen[4];
    uint32_t px = rawPx / coordScale;
    uint32_t py = rawPy / coordScale;
    if (px > kLiuqinTouchLogicalMaxY) px = kLiuqinTouchLogicalMaxY;
    if (py > kLiuqinTouchLogicalMaxX) py = kLiuqinTouchLogicalMaxX;

    uint32_t pressure = (static_cast<uint32_t>(pen[5]) << 8) | pen[6];
    if (pressure > kLiuqinPenPressureMax) pressure = kLiuqinPenPressureMax;

    const int32_t portraitTiltX = static_cast<int8_t>(pen[7]);
    const int32_t portraitTiltY = static_cast<int8_t>(pen[8]);
    const uint32_t distance = (static_cast<uint32_t>(pen[9]) << 8) | pen[10];
    const uint8_t buttons = pen[11] & 0x03u;
    const uint8_t battery = pen[12];

    const bool tipDown = pressure > 0u;
    const bool inRange = tipDown || distance > 0u;
    if (!inRange) return false;

    out.x = static_cast<uint16_t>(py);
    out.y = static_cast<uint16_t>(kLiuqinTouchLogicalMaxY - px);
    out.pressure = static_cast<uint16_t>(pressure);
    // Rotate tilt vectors into landscape coordinates matching (x = +py, y = -px).
    out.tiltX = liuqinClampTilt(portraitTiltY);
    out.tiltY = liuqinClampTilt(-portraitTiltX);
    out.buttons = buttons;
    out.battery = battery;
    out.tipDown = tipDown;
    out.inRange = true;
    return true;
}

// Encodes a 10-byte USB HID Digitizer Pen report (Report ID 0x1c) matching kTouchDescriptor.
inline void liuqinBuildPenHidReport(const LiuqinPenSample &pen, uint8_t report[kLiuqinPenReportBytes]) {
    uint8_t flags = 0u;
    if (pen.inRange) {
        if (pen.tipDown) flags |= 0x01u;           // Tip Switch
        if (pen.buttons & 0x01u) flags |= 0x02u;   // Barrel Switch (primary button)
        if (pen.buttons & 0x02u) flags |= 0x04u;   // Eraser / secondary button
        flags |= 0x08u;                            // In Range
    }
    report[0] = kLiuqinPenReportId;
    report[1] = flags;
    report[2] = static_cast<uint8_t>(pen.x & 0xffu);
    report[3] = static_cast<uint8_t>(pen.x >> 8);
    report[4] = static_cast<uint8_t>(pen.y & 0xffu);
    report[5] = static_cast<uint8_t>(pen.y >> 8);
    const uint16_t p = pen.inRange ? pen.pressure : 0u;
    report[6] = static_cast<uint8_t>(p & 0xffu);
    report[7] = static_cast<uint8_t>(p >> 8);
    report[8] = static_cast<uint8_t>(pen.inRange ? pen.tiltX : 0);
    report[9] = static_cast<uint8_t>(pen.inRange ? pen.tiltY : 0);
}
