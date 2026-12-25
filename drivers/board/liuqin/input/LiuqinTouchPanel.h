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

inline constexpr uint32_t kLiuqinTouchRawMaxX = 18000u;
inline constexpr uint32_t kLiuqinTouchRawMaxY = 28800u;
inline constexpr uint16_t kLiuqinTouchLogicalMaxX = 2879u;
inline constexpr uint16_t kLiuqinTouchLogicalMaxY = 1799u;
inline constexpr unsigned kLiuqinTouchMaxContacts = 10u;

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
inline unsigned liuqinDecodeTouchFrame(const uint8_t data[65], LiuqinTouchContact out[kLiuqinTouchMaxContacts]) {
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
