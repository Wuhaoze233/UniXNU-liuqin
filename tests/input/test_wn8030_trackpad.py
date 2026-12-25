#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile and execute C11 and C++17 ASAN/UBSAN host tests for Wn8030Trackpad.h,
userland/osk/liuqin_osk_policy.h, userland/osk/liuqin_osk_daemon.c, and LaunchAgent plist."""
from __future__ import annotations

from pathlib import Path
import plistlib
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
INPUT_DIR = ROOT / 'drivers/board/liuqin/input'
OSK_DIR = ROOT / 'userland/osk'

SHARED_TEST_SRC = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#ifndef __cplusplus
#include <stdbool.h>
#endif

#include "Wn8030.h"
#include "Wn8030Trackpad.h"
#include "liuqin_osk_policy.h"

static Wn8030TrackpadContact mk_contact(uint8_t id, uint16_t x, uint16_t y, bool tip, bool conf)
{
    Wn8030TrackpadContact c;
    c.id = id;
    c.x = x;
    c.y = y;
    c.tip = tip;
    c.in_range = tip;
    c.confidence = conf;
    return c;
}

static Wn8030TrackpadFrame mk_empty_frame(uint8_t buttons)
{
    Wn8030TrackpadFrame f;
    memset(&f, 0, sizeof(f));
    f.buttons = buttons;
    return f;
}

static void add_contact(Wn8030TrackpadFrame *f, uint8_t id, uint16_t x, uint16_t y, bool tip, bool conf)
{
    assert(f->count < WN8030_TP_MAX_CONTACTS);
    f->contacts[f->count++] = mk_contact(id, x, y, tip, conf);
}

static void put_wire_slot(uint8_t rep[WN8030_TP_REPORT_BYTES], uint32_t slot,
                          uint8_t flags, uint8_t id, uint16_t x, uint16_t y)
{
    uint8_t *p = rep + 2u + 6u * slot;
    p[0] = flags;
    p[1] = id;
    p[2] = (uint8_t)(x & 0xffu);
    p[3] = (uint8_t)(x >> 8);
    p[4] = (uint8_t)(y & 0xffu);
    p[5] = (uint8_t)(y >> 8);
}

static LiuqinOskEvent mk_osk_evt(LiuqinOskEventType type, uint64_t now_ms)
{
    LiuqinOskEvent e;
    memset(&e, 0, sizeof(e));
    e.type = type;
    e.now_ms = now_ms;
    return e;
}

static void test_tap_vs_move_vs_drag(void)
{
    Wn8030Trackpad tp;
    wn8030_tp_init(&tp, NULL);
    Wn8030GestureOutput out;

    /* 1. Quick 1-finger tap with slight micro-wobble (< tap_max_move, <= tap_max_ms) -> LEFT tap click, zero drift. */
    Wn8030TrackpadFrame f = mk_empty_frame(0u);
    add_contact(&f, 1u, 1000u, 900u, true, true);
    assert(!wn8030_tp_process_frame(&tp, &f, 100u, &out));

    f = mk_empty_frame(0u);
    add_contact(&f, 1u, 1012u, 906u, true, true); /* octant dist = 15 < 36 */
    assert(!wn8030_tp_process_frame(&tp, &f, 150u, &out));
    assert(!out.has_pointer && out.dx == 0 && out.dy == 0);

    f = mk_empty_frame(0u); /* lift at +90ms <= 200ms */
    assert(wn8030_tp_process_frame(&tp, &f, 190u, &out));
    assert(out.tap_click_buttons == WN8030_TP_BTN_LEFT);
    assert(!out.has_pointer && out.gesture == WN8030_GESTURE_NONE);

    uint8_t press[WN8030_TP_POINTER_BYTES], rel[WN8030_TP_POINTER_BYTES];
    assert(wn8030_tp_encode_tap_reports(&out, press, rel));
    assert(press[0] == WN8030_TP_POINTER_ID && press[1] == WN8030_TP_BTN_LEFT);
    assert(rel[0] == WN8030_TP_POINTER_ID && rel[1] == 0u);

    /* 2. Long hold (> tap_max_ms) without moving -> NO tap click on lift. */
    f = mk_empty_frame(0u);
    add_contact(&f, 1u, 1000u, 900u, true, true);
    assert(!wn8030_tp_process_frame(&tp, &f, 300u, &out));
    assert(!wn8030_tp_process_frame(&tp, &f, 520u, &out)); /* +220ms > 200ms */
    f = mk_empty_frame(0u);
    assert(!wn8030_tp_process_frame(&tp, &f, 540u, &out));
    assert(out.tap_click_buttons == 0u);

    /* 3. 1-finger move exceeding tap_max_move cancels tap and preserves exact 1:2 motion + remainder. */
    f = mk_empty_frame(0u);
    add_contact(&f, 2u, 500u, 500u, true, true);
    assert(!wn8030_tp_process_frame(&tp, &f, 700u, &out));

    f = mk_empty_frame(0u);
    add_contact(&f, 2u, 541u, 520u, true, true); /* total dx=+41, dy=+20 -> octant 51 >= 36 */
    assert(wn8030_tp_process_frame(&tp, &f, 725u, &out));
    assert(out.has_pointer && out.dx == 20 && out.dy == 10 && out.buttons == 0u); /* remainder x=+1 */

    f = mk_empty_frame(0u);
    add_contact(&f, 2u, 544u, 524u, true, true); /* +3 in X (+1 rem = +4 -> dx=+2), +4 in Y -> dy=+2 */
    assert(wn8030_tp_process_frame(&tp, &f, 740u, &out));
    assert(out.has_pointer && out.dx == 2 && out.dy == 2);

    uint8_t ptr[WN8030_TP_POINTER_BYTES];
    assert(wn8030_tp_encode_pointer_report(&out, ptr) == WN8030_TP_POINTER_BYTES);
    assert(ptr[0] == WN8030_TP_POINTER_ID && ptr[1] == 0u);
    assert((int16_t)((uint16_t)ptr[2] | ((uint16_t)ptr[3] << 8)) == 2);
    assert((int16_t)((uint16_t)ptr[4] | ((uint16_t)ptr[5] << 8)) == 2);

    /* Lifting after move must NOT emit a tap click. */
    f = mk_empty_frame(0u);
    assert(!wn8030_tp_process_frame(&tp, &f, 760u, &out));
    assert(out.tap_click_buttons == 0u);

    /* 4. Contact ID change mid-1-finger stroke re-anchors with ZERO cursor jump. */
    f = mk_empty_frame(0u);
    add_contact(&f, 3u, 200u, 200u, true, true);
    assert(!wn8030_tp_process_frame(&tp, &f, 800u, &out));
    f = mk_empty_frame(0u);
    add_contact(&f, 4u, 2000u, 1500u, true, true); /* huge position change on ID swap */
    assert(!wn8030_tp_process_frame(&tp, &f, 810u, &out));
    assert(!out.has_pointer && out.dx == 0 && out.dy == 0);
    f = mk_empty_frame(0u);
    assert(!wn8030_tp_process_frame(&tp, &f, 830u, &out));

    /* 5. Physical click & drag (including 2-finger clickpad drag) + physical 2-finger right click. */
    f = mk_empty_frame(WN8030_TP_BTN_LEFT);
    add_contact(&f, 1u, 1000u, 1000u, true, true);
    assert(wn8030_tp_process_frame(&tp, &f, 1000u, &out));
    assert(out.has_pointer && out.buttons == WN8030_TP_BTN_LEFT && out.dx == 0 && out.dy == 0);

    f = mk_empty_frame(WN8030_TP_BTN_LEFT);
    add_contact(&f, 1u, 1040u, 980u, true, true);
    assert(wn8030_tp_process_frame(&tp, &f, 1020u, &out));
    assert(out.has_pointer && out.buttons == WN8030_TP_BTN_LEFT && out.dx == 20 && out.dy == -10);

    /* Rest a 2nd finger while LEFT is latched: button stays LEFT, moving 2nd finger drags cleanly. */
    f = mk_empty_frame(WN8030_TP_BTN_LEFT);
    add_contact(&f, 1u, 1040u, 980u, true, true);
    add_contact(&f, 2u, 1400u, 900u, true, true);
    assert(!wn8030_tp_process_frame(&tp, &f, 1030u, &out)); /* count change -> zero jump */

    f = mk_empty_frame(WN8030_TP_BTN_LEFT);
    add_contact(&f, 1u, 1040u, 980u, true, true); /* thumb still */
    add_contact(&f, 2u, 1460u, 920u, true, true); /* index drags +60,+20 */
    assert(wn8030_tp_process_frame(&tp, &f, 1045u, &out));
    assert(out.has_pointer && out.buttons == WN8030_TP_BTN_LEFT && out.dx == 30 && out.dy == 10);

    /* Release physical button + lift fingers -> buttons=0, NO tap click. */
    f = mk_empty_frame(0u);
    assert(wn8030_tp_process_frame(&tp, &f, 1060u, &out));
    assert(out.has_pointer && out.buttons == 0u && out.tap_click_buttons == 0u);

    /* Physical click started with 2 fingers down -> RIGHT click. */
    f = mk_empty_frame(WN8030_TP_BTN_LEFT);
    add_contact(&f, 1u, 800u, 800u, true, true);
    add_contact(&f, 2u, 1100u, 800u, true, true);
    assert(wn8030_tp_process_frame(&tp, &f, 1200u, &out));
    assert(out.has_pointer && out.buttons == WN8030_TP_BTN_RIGHT);
    f = mk_empty_frame(0u);
    assert(wn8030_tp_process_frame(&tp, &f, 1230u, &out));
    assert(out.has_pointer && out.buttons == 0u);
}

static void test_palm_rejection_while_typing(void)
{
    Wn8030Trackpad tp;
    wn8030_tp_init(&tp, NULL);
    Wn8030GestureOutput out;

    /* Modifier-only Report 0x05 (Left Cmd = 0x08) must NOT trigger palm rejection. */
    uint8_t kbd[WN8030_TP_KEYBOARD_BYTES];
    memset(kbd, 0, sizeof(kbd));
    kbd[0] = WN8030_TP_KEYBOARD_ID;
    kbd[1] = WN8030_HID_MOD_LGUI;
    assert(!wn8030_tp_notify_key_report(&tp, kbd, 1000u));
    assert(!wn8030_tp_is_palm_suppressed(&tp, 1010u));

    /* Non-modifier key press ('a' = 0x04) activates 250ms palm rejection window. */
    kbd[3] = 0x04u;
    assert(wn8030_tp_notify_key_report(&tp, kbd, 1000u));
    assert(wn8030_tp_is_palm_suppressed(&tp, 1000u));
    assert(wn8030_tp_is_palm_suppressed(&tp, 1249u));
    assert(!wn8030_tp_is_palm_suppressed(&tp, 1250u));

    /* Key release report at 1100ms must NOT extend the 250ms window past 1250ms. */
    kbd[1] = 0u;
    kbd[3] = 0u;
    assert(!wn8030_tp_notify_key_report(&tp, kbd, 1100u));
    assert(!wn8030_tp_is_palm_suppressed(&tp, 1250u));

    /* Brushing trackpad during [1000, 1250): suppressed, zero motion, zero tap! */
    Wn8030TrackpadFrame f = mk_empty_frame(0u);
    add_contact(&f, 1u, 400u, 1400u, true, true);
    assert(!wn8030_tp_process_frame(&tp, &f, 1050u, &out));
    assert(out.suppressed_by_palm);

    f = mk_empty_frame(0u);
    add_contact(&f, 1u, 600u, 1400u, true, true); /* +200 counts brushed during typing */
    assert(!wn8030_tp_process_frame(&tp, &f, 1150u, &out));
    assert(out.suppressed_by_palm && !out.has_pointer && out.dx == 0);

    /* Lift during palm window must NOT emit a tap-click. */
    f = mk_empty_frame(0u);
    assert(!wn8030_tp_process_frame(&tp, &f, 1200u, &out));
    assert(out.tap_click_buttons == 0u);

    /* Touch resting through window expiry at 1250ms: resumes smoothly with ZERO jump. */
    f = mk_empty_frame(0u);
    add_contact(&f, 1u, 1000u, 800u, true, true);
    assert(!wn8030_tp_process_frame(&tp, &f, 1240u, &out));
    assert(out.suppressed_by_palm);

    /* At t=1260ms (>= 1250ms): move +40 from 1000 -> 1040. */
    f = mk_empty_frame(0u);
    add_contact(&f, 1u, 1040u, 800u, true, true);
    assert(wn8030_tp_process_frame(&tp, &f, 1260u, &out));
    assert(!out.suppressed_by_palm && out.has_pointer && out.dx == 20 && out.dy == 0);

    /* Hardware confidence=0 palm contact is always ignored even outside typing window. */
    f = mk_empty_frame(0u);
    add_contact(&f, 5u, 1500u, 1500u, true, false); /* palm */
    assert(!wn8030_tp_process_frame(&tp, &f, 2000u, &out));
    assert(!out.has_pointer && out.tap_click_buttons == 0u);
}

static void test_two_finger_scroll_and_right_click(void)
{
    Wn8030Trackpad tp;
    wn8030_tp_init(&tp, NULL);
    Wn8030GestureOutput out;

    /* 1. Natural scrolling (default true): fractional accumulator + vertical & horizontal scroll. */
    Wn8030TrackpadFrame f = mk_empty_frame(0u);
    add_contact(&f, 1u, 800u, 1000u, true, true);
    add_contact(&f, 2u, 1200u, 1000u, true, true);
    assert(!wn8030_tp_process_frame(&tp, &f, 100u, &out));

    /* Three small upward 20-count moves (total -60 in canonical Y -> +60 scroll_rem_y -> +1 step, +12 rem). */
    f = mk_empty_frame(0u);
    add_contact(&f, 1u, 800u, 980u, true, true);
    add_contact(&f, 2u, 1200u, 980u, true, true);
    assert(!wn8030_tp_process_frame(&tp, &f, 115u, &out)); /* +20 < 48 */

    f = mk_empty_frame(0u);
    add_contact(&f, 1u, 800u, 960u, true, true);
    add_contact(&f, 2u, 1200u, 960u, true, true);
    assert(!wn8030_tp_process_frame(&tp, &f, 130u, &out)); /* +40 < 48 */

    f = mk_empty_frame(0u);
    add_contact(&f, 1u, 800u, 940u, true, true);
    add_contact(&f, 2u, 1200u, 940u, true, true);
    assert(wn8030_tp_process_frame(&tp, &f, 145u, &out)); /* +60 -> wheel_y=+1, rem=+12 */
    assert(out.has_pointer && out.wheel_y == 1 && out.wheel_x == 0 && out.dx == 0 && out.dy == 0);

    /* Another -36 counts (+12 rem = +48 -> wheel_y=+1, rem=0) + horizontal +96 counts -> wheel_x=+2. */
    f = mk_empty_frame(0u);
    add_contact(&f, 1u, 896u, 904u, true, true);
    add_contact(&f, 2u, 1296u, 904u, true, true);
    assert(wn8030_tp_process_frame(&tp, &f, 160u, &out));
    assert(out.has_pointer && out.wheel_y == 1 && out.wheel_x == 2);

    /* Staggered lift 2 -> 1 -> 0: lift debounce suppresses cursor jump and no right-click tap fires. */
    f = mk_empty_frame(0u);
    add_contact(&f, 1u, 896u, 904u, true, true);
    assert(!wn8030_tp_process_frame(&tp, &f, 170u, &out));
    f = mk_empty_frame(0u);
    add_contact(&f, 1u, 920u, 910u, true, true); /* jitter during 40ms lift debounce */
    assert(!wn8030_tp_process_frame(&tp, &f, 185u, &out));
    assert(!out.has_pointer && out.dx == 0 && out.dy == 0);
    f = mk_empty_frame(0u);
    assert(!wn8030_tp_process_frame(&tp, &f, 195u, &out));
    assert(out.tap_click_buttons == 0u);

    /* 2. Non-natural scrolling toggle reverses both vertical and horizontal signs. */
    Wn8030TrackpadConfig cfg;
    wn8030_tp_default_config(&cfg);
    cfg.natural_scroll = false;
    wn8030_tp_init(&tp, &cfg);

    f = mk_empty_frame(0u);
    add_contact(&f, 1u, 800u, 1000u, true, true);
    add_contact(&f, 2u, 1200u, 1000u, true, true);
    assert(!wn8030_tp_process_frame(&tp, &f, 300u, &out));

    f = mk_empty_frame(0u);
    add_contact(&f, 1u, 896u, 952u, true, true); /* dx=+96, dy=-48 */
    add_contact(&f, 2u, 1296u, 952u, true, true);
    assert(wn8030_tp_process_frame(&tp, &f, 320u, &out));
    assert(out.has_pointer && out.wheel_y == -1 && out.wheel_x == -2);

    f = mk_empty_frame(0u);
    assert(!wn8030_tp_process_frame(&tp, &f, 350u, &out));

    /* 3. Staggered 2-finger tap (1 -> 2 -> 1 -> 0 within 100ms) -> RIGHT tap-click, zero scroll/move. */
    f = mk_empty_frame(0u);
    add_contact(&f, 1u, 1000u, 900u, true, true);
    assert(!wn8030_tp_process_frame(&tp, &f, 500u, &out));

    f = mk_empty_frame(0u);
    add_contact(&f, 1u, 1004u, 902u, true, true);
    add_contact(&f, 2u, 1300u, 900u, true, true);
    assert(!wn8030_tp_process_frame(&tp, &f, 512u, &out));

    f = mk_empty_frame(0u);
    add_contact(&f, 1u, 1008u, 905u, true, true);
    add_contact(&f, 2u, 1305u, 903u, true, true);
    assert(!wn8030_tp_process_frame(&tp, &f, 560u, &out));

    f = mk_empty_frame(0u);
    add_contact(&f, 1u, 1010u, 906u, true, true);
    assert(!wn8030_tp_process_frame(&tp, &f, 580u, &out));

    f = mk_empty_frame(0u);
    assert(wn8030_tp_process_frame(&tp, &f, 595u, &out));
    assert(out.tap_click_buttons == WN8030_TP_BTN_RIGHT);
    assert(!out.has_pointer && out.wheel_x == 0 && out.wheel_y == 0);
}

static void run_3finger_swipe(Wn8030Trackpad *tp, uint64_t t0, int32_t dx, int32_t dy,
                              Wn8030GestureAction want_action, uint8_t want_mod, uint8_t want_key)
{
    Wn8030GestureOutput out;
    Wn8030TrackpadFrame f = mk_empty_frame(0u);
    add_contact(&f, 1u, 1100u, 900u, true, true);
    add_contact(&f, 2u, 1400u, 900u, true, true);
    add_contact(&f, 3u, 1700u, 900u, true, true);
    assert(!wn8030_tp_process_frame(tp, &f, t0, &out));

    /* Halfway sub-threshold step (hysteresis): must NOT trigger yet. */
    f = mk_empty_frame(0u);
    add_contact(&f, 1u, (uint16_t)(1100 + dx / 2), (uint16_t)(900 + dy / 2), true, true);
    add_contact(&f, 2u, (uint16_t)(1400 + dx / 2), (uint16_t)(900 + dy / 2), true, true);
    add_contact(&f, 3u, (uint16_t)(1700 + dx / 2), (uint16_t)(900 + dy / 2), true, true);
    assert(!wn8030_tp_process_frame(tp, &f, t0 + 20u, &out));
    assert(out.gesture == WN8030_GESTURE_NONE);

    /* Full swipe crosses threshold -> one-shot trigger. */
    f = mk_empty_frame(0u);
    add_contact(&f, 1u, (uint16_t)(1100 + dx), (uint16_t)(900 + dy), true, true);
    add_contact(&f, 2u, (uint16_t)(1400 + dx), (uint16_t)(900 + dy), true, true);
    add_contact(&f, 3u, (uint16_t)(1700 + dx), (uint16_t)(900 + dy), true, true);
    assert(wn8030_tp_process_frame(tp, &f, t0 + 40u, &out));
    assert(out.gesture == want_action);
    assert(out.shortcut_modifiers == want_mod);
    assert(out.shortcut_keycode == want_key);

    uint8_t kp[WN8030_TP_KEYBOARD_BYTES], kr[WN8030_TP_KEYBOARD_BYTES];
    assert(wn8030_tp_encode_shortcut_reports(&out, kp, kr));
    assert(kp[0] == WN8030_TP_KEYBOARD_ID && kp[1] == want_mod && kp[3] == want_key);
    assert(kr[0] == WN8030_TP_KEYBOARD_ID && kr[1] == 0u && kr[3] == 0u);

    /* Continuing further AND reversing direction before lifting must NOT re-trigger! */
    f = mk_empty_frame(0u);
    add_contact(&f, 1u, (uint16_t)(1100 + dx + dx / 2), (uint16_t)(900 + dy + dy / 2), true, true);
    add_contact(&f, 2u, (uint16_t)(1400 + dx + dx / 2), (uint16_t)(900 + dy + dy / 2), true, true);
    add_contact(&f, 3u, (uint16_t)(1700 + dx + dx / 2), (uint16_t)(900 + dy + dy / 2), true, true);
    assert(!wn8030_tp_process_frame(tp, &f, t0 + 60u, &out));
    assert(out.gesture == WN8030_GESTURE_NONE);

    f = mk_empty_frame(0u);
    add_contact(&f, 1u, (uint16_t)(1100 - dx), (uint16_t)(900 - dy), true, true);
    add_contact(&f, 2u, (uint16_t)(1400 - dx), (uint16_t)(900 - dy), true, true);
    add_contact(&f, 3u, (uint16_t)(1700 - dx), (uint16_t)(900 - dy), true, true);
    assert(!wn8030_tp_process_frame(tp, &f, t0 + 80u, &out));
    assert(out.gesture == WN8030_GESTURE_NONE);

    /* Staggered lift 3 -> 2 -> 1 -> 0 must NOT scroll, jump cursor, or tap. */
    f = mk_empty_frame(0u);
    add_contact(&f, 1u, (uint16_t)(1100 - dx), (uint16_t)(900 - dy), true, true);
    add_contact(&f, 2u, (uint16_t)(1400 - dx), (uint16_t)(900 - dy), true, true);
    assert(!wn8030_tp_process_frame(tp, &f, t0 + 90u, &out));
    f = mk_empty_frame(0u);
    add_contact(&f, 1u, (uint16_t)(1200 - dx), (uint16_t)(950 - dy), true, true);
    assert(!wn8030_tp_process_frame(tp, &f, t0 + 100u, &out));
    f = mk_empty_frame(0u);
    assert(!wn8030_tp_process_frame(tp, &f, t0 + 110u, &out));
    assert(!out.has_pointer && out.tap_click_buttons == 0u && out.gesture == WN8030_GESTURE_NONE);
}

static void test_three_finger_gestures(void)
{
    Wn8030Trackpad tp;
    wn8030_tp_init(&tp, NULL);
    Wn8030GestureOutput out;

    /* Mission Control (up), App Expose (down), Space Right (left), Space Left (right). */
    run_3finger_swipe(&tp, 100u, 0, -260, WN8030_GESTURE_MISSION_CONTROL, WN8030_HID_MOD_LCTRL, WN8030_HID_KEY_UP);
    run_3finger_swipe(&tp, 400u, 0, +260, WN8030_GESTURE_APP_EXPOSE, WN8030_HID_MOD_LCTRL, WN8030_HID_KEY_DOWN);
    run_3finger_swipe(&tp, 700u, -260, 0, WN8030_GESTURE_SPACE_RIGHT, WN8030_HID_MOD_LCTRL, WN8030_HID_KEY_RIGHT);
    run_3finger_swipe(&tp, 1000u, +260, 0, WN8030_GESTURE_SPACE_LEFT, WN8030_HID_MOD_LCTRL, WN8030_HID_KEY_LEFT);

    /* Ambiguous 45-degree diagonal swipe does NOT misfire. */
    Wn8030TrackpadFrame f = mk_empty_frame(0u);
    add_contact(&f, 1u, 1100u, 900u, true, true);
    add_contact(&f, 2u, 1400u, 900u, true, true);
    add_contact(&f, 3u, 1700u, 900u, true, true);
    assert(!wn8030_tp_process_frame(&tp, &f, 1300u, &out));
    f = mk_empty_frame(0u);
    add_contact(&f, 1u, 1350u, 650u, true, true); /* +250, -250 */
    add_contact(&f, 2u, 1650u, 650u, true, true);
    add_contact(&f, 3u, 1950u, 650u, true, true);
    assert(!wn8030_tp_process_frame(&tp, &f, 1340u, &out));
    assert(out.gesture == WN8030_GESTURE_NONE);
}

static void test_four_and_five_finger_pinch_spread_and_wire_reports(void)
{
    Wn8030Trackpad tp;
    wn8030_tp_init(&tp, NULL);
    Wn8030GestureOutput out;

    /* 1. 4-finger pinch IN -> Launchpad (F4), one-shot until lift. */
    Wn8030TrackpadFrame f = mk_empty_frame(0u);
    add_contact(&f, 1u, 1000u, 600u, true, true);
    add_contact(&f, 2u, 1800u, 600u, true, true);
    add_contact(&f, 3u, 1000u, 1200u, true, true);
    add_contact(&f, 4u, 1800u, 1200u, true, true); /* spread = 400 + 150 = 550 */
    assert(!wn8030_tp_process_frame(&tp, &f, 100u, &out));

    /* Sub-threshold pinch (-100) -> does not trigger yet. */
    f = mk_empty_frame(0u);
    add_contact(&f, 1u, 1080u, 640u, true, true);
    add_contact(&f, 2u, 1720u, 640u, true, true);
    add_contact(&f, 3u, 1080u, 1160u, true, true);
    add_contact(&f, 4u, 1720u, 1160u, true, true);
    assert(!wn8030_tp_process_frame(&tp, &f, 120u, &out));

    /* Full pinch (-340 <= -180) -> LAUNCHPAD! */
    f = mk_empty_frame(0u);
    add_contact(&f, 1u, 1250u, 780u, true, true);
    add_contact(&f, 2u, 1550u, 780u, true, true);
    add_contact(&f, 3u, 1250u, 1020u, true, true);
    add_contact(&f, 4u, 1550u, 1020u, true, true);
    assert(wn8030_tp_process_frame(&tp, &f, 140u, &out));
    assert(out.gesture == WN8030_GESTURE_LAUNCHPAD);
    assert(out.shortcut_modifiers == WN8030_HID_MOD_NONE && out.shortcut_keycode == WN8030_HID_KEY_F4);

    /* Spreading back out before lifting must NOT trigger Show Desktop. */
    f = mk_empty_frame(0u);
    add_contact(&f, 1u, 900u, 500u, true, true);
    add_contact(&f, 2u, 1900u, 500u, true, true);
    add_contact(&f, 3u, 900u, 1300u, true, true);
    add_contact(&f, 4u, 1900u, 1300u, true, true);
    assert(!wn8030_tp_process_frame(&tp, &f, 160u, &out));

    f = mk_empty_frame(0u);
    assert(!wn8030_tp_process_frame(&tp, &f, 180u, &out));

    /* 2. 4-finger spread OUT via 21-byte Report 0x19 hybrid multi-packet reassembly -> Show Desktop (F11)! */
    uint8_t p1[WN8030_TP_REPORT_BYTES], p2[WN8030_TP_REPORT_BYTES];
    uint8_t norm1[WN8030_TP_REPORT_BYTES], norm2[WN8030_TP_REPORT_BYTES];

    /* Anchor frame (4 fingers clustered close, spread = 210): packet 1 has count=4, packet 2 has count=0. */
    memset(p1, 0, sizeof(p1)); memset(p2, 0, sizeof(p2));
    p1[0] = WN8030_TP_REPORT_ID; p1[20] = 4u;
    put_wire_slot(p1, 0u, 0x07u, 1u, 1250u, 780u);
    put_wire_slot(p1, 1u, 0x07u, 2u, 1550u, 780u);
    put_wire_slot(p1, 2u, 0x07u, 3u, 1250u, 1020u);
    p2[0] = WN8030_TP_REPORT_ID; p2[20] = 0u;
    put_wire_slot(p2, 0u, 0x07u, 4u, 1550u, 1020u);
    wn8030_touchpad_report(p1, norm1);
    wn8030_touchpad_report(p2, norm2);
    assert(!wn8030_tp_process_report(&tp, norm1, 300u, &out));
    assert(!wn8030_tp_process_report(&tp, norm2, 302u, &out));

    /* Spread frame (spread = 550, delta = +340 >= +180): triggers SHOW_DESKTOP! */
    memset(p1, 0, sizeof(p1)); memset(p2, 0, sizeof(p2));
    p1[0] = WN8030_TP_REPORT_ID; p1[20] = 4u;
    put_wire_slot(p1, 0u, 0x07u, 1u, 1000u, 600u);
    put_wire_slot(p1, 1u, 0x07u, 2u, 1800u, 600u);
    put_wire_slot(p1, 2u, 0x07u, 3u, 1000u, 1200u);
    p2[0] = WN8030_TP_REPORT_ID; p2[20] = 0u;
    put_wire_slot(p2, 0u, 0x07u, 4u, 1800u, 1200u);
    wn8030_touchpad_report(p1, norm1);
    wn8030_touchpad_report(p2, norm2);
    assert(!wn8030_tp_process_report(&tp, norm1, 340u, &out));
    assert(wn8030_tp_process_report(&tp, norm2, 342u, &out));
    assert(out.gesture == WN8030_GESTURE_SHOW_DESKTOP);
    assert(out.shortcut_modifiers == WN8030_HID_MOD_NONE && out.shortcut_keycode == WN8030_HID_KEY_F11);

    /* Lift all fingers via empty 21-byte report. */
    memset(p1, 0, sizeof(p1)); p1[0] = WN8030_TP_REPORT_ID;
    wn8030_touchpad_report(p1, norm1);
    assert(!wn8030_tp_process_report(&tp, norm1, 360u, &out));

    /* 3. 5-finger pinch IN via raw 21-byte hybrid packets -> Launchpad. */
    memset(p1, 0, sizeof(p1)); memset(p2, 0, sizeof(p2));
    p1[0] = WN8030_TP_REPORT_ID; p1[20] = 5u;
    put_wire_slot(p1, 0u, 0x07u, 1u, 900u, 500u);
    put_wire_slot(p1, 1u, 0x07u, 2u, 1900u, 500u);
    put_wire_slot(p1, 2u, 0x07u, 3u, 900u, 1300u);
    p2[0] = WN8030_TP_REPORT_ID; p2[20] = 0u;
    put_wire_slot(p2, 0u, 0x07u, 4u, 1900u, 1300u);
    put_wire_slot(p2, 1u, 0x07u, 5u, 1400u, 1400u);
    assert(!wn8030_tp_process_raw_report(&tp, p1, 500u, &out));
    assert(!wn8030_tp_process_raw_report(&tp, p2, 502u, &out));

    memset(p1, 0, sizeof(p1)); memset(p2, 0, sizeof(p2));
    p1[0] = WN8030_TP_REPORT_ID; p1[20] = 5u;
    put_wire_slot(p1, 0u, 0x07u, 1u, 1280u, 820u);
    put_wire_slot(p1, 1u, 0x07u, 2u, 1520u, 820u);
    put_wire_slot(p1, 2u, 0x07u, 3u, 1280u, 980u);
    p2[0] = WN8030_TP_REPORT_ID; p2[20] = 0u;
    put_wire_slot(p2, 0u, 0x07u, 4u, 1520u, 980u);
    put_wire_slot(p2, 1u, 0x07u, 5u, 1400u, 1000u);
    assert(!wn8030_tp_process_raw_report(&tp, p1, 540u, &out));
    assert(wn8030_tp_process_raw_report(&tp, p2, 542u, &out));
    assert(out.gesture == WN8030_GESTURE_LAUNCHPAD);
}

static void test_osk_policy_state_machine(void)
{
    LiuqinOskPolicy pol;
    liuqin_osk_init(&pol, NULL);

    /* 1. Startup with cover attached and OSK already visible -> immediate HIDE. */
    LiuqinOskEvent ev = mk_osk_evt(LIUQIN_OSK_EVT_INIT, 0u);
    ev.cover_attached = true;
    ev.osk_visible = true;
    LiuqinOskDecision d = liuqin_osk_step(&pol, &ev);
    assert(d.action == LIUQIN_OSK_ACTION_HIDE && !d.osk_visible && d.has_physical_keyboard);

    /* 2. Touch while cover is attached -> NONE. */
    ev = mk_osk_evt(LIUQIN_OSK_EVT_TOUCH_INPUT, 500u);
    d = liuqin_osk_step(&pol, &ev);
    assert(d.action == LIUQIN_OSK_ACTION_NONE && !d.osk_visible);

    /* 3. Brief cover detach glitch (50ms < 150ms debounce) bounced back -> cancelled, no OSK. */
    ev = mk_osk_evt(LIUQIN_OSK_EVT_COVER_DETACHED, 1000u);
    d = liuqin_osk_step(&pol, &ev);
    assert(d.action == LIUQIN_OSK_ACTION_NONE && d.next_timer_ms == 150u && d.cover_attached);

    ev = mk_osk_evt(LIUQIN_OSK_EVT_TOUCH_INPUT, 1040u);
    d = liuqin_osk_step(&pol, &ev);
    assert(d.action == LIUQIN_OSK_ACTION_NONE && !d.osk_visible);

    ev = mk_osk_evt(LIUQIN_OSK_EVT_COVER_ATTACHED, 1050u);
    d = liuqin_osk_step(&pol, &ev);
    assert(d.action == LIUQIN_OSK_ACTION_NONE && d.next_timer_ms == 0u && d.cover_attached);

    /* 4. Real cover detach (>= 150ms) stays hidden until touch/stylus input, then SHOW. */
    ev = mk_osk_evt(LIUQIN_OSK_EVT_COVER_DETACHED, 2000u);
    d = liuqin_osk_step(&pol, &ev);
    assert(d.action == LIUQIN_OSK_ACTION_NONE && d.next_timer_ms == 150u);

    ev = mk_osk_evt(LIUQIN_OSK_EVT_TICK, 2150u);
    d = liuqin_osk_step(&pol, &ev);
    assert(d.action == LIUQIN_OSK_ACTION_NONE && !d.cover_attached && !d.osk_visible && d.next_timer_ms == 0u);

    ev = mk_osk_evt(LIUQIN_OSK_EVT_TOUCH_INPUT, 2200u);
    d = liuqin_osk_step(&pol, &ev);
    assert(d.action == LIUQIN_OSK_ACTION_SHOW && d.osk_visible);

    /* 5. Hardware key press while OSK visible -> immediate HIDE + 300ms touch cooldown. */
    ev = mk_osk_evt(LIUQIN_OSK_EVT_HW_KEY_PRESS, 2300u);
    d = liuqin_osk_step(&pol, &ev);
    assert(d.action == LIUQIN_OSK_ACTION_HIDE && !d.osk_visible);

    ev = mk_osk_evt(LIUQIN_OSK_EVT_TOUCH_INPUT, 2400u); /* 100ms < 300ms cooldown */
    d = liuqin_osk_step(&pol, &ev);
    assert(d.action == LIUQIN_OSK_ACTION_NONE && !d.osk_visible);

    ev = mk_osk_evt(LIUQIN_OSK_EVT_TOUCH_INPUT, 2650u); /* 350ms >= 300ms -> SHOW */
    d = liuqin_osk_step(&pol, &ev);
    assert(d.action == LIUQIN_OSK_ACTION_SHOW && d.osk_visible);

    /* 6. User override lock (USER_HIDDEN): manual dismiss suppresses subsequent touches until reset/re-detach. */
    ev = mk_osk_evt(LIUQIN_OSK_EVT_USER_DISMISS, 3000u);
    d = liuqin_osk_step(&pol, &ev);
    assert(d.action == LIUQIN_OSK_ACTION_NONE && !d.osk_visible &&
           d.override_lock == LIUQIN_OSK_OVERRIDE_USER_HIDDEN);

    ev = mk_osk_evt(LIUQIN_OSK_EVT_TOUCH_INPUT, 4000u);
    d = liuqin_osk_step(&pol, &ev);
    assert(d.action == LIUQIN_OSK_ACTION_NONE && !d.osk_visible);

    /* Attaching then detaching the cover clears USER_HIDDEN and restores auto-OSK. */
    ev = mk_osk_evt(LIUQIN_OSK_EVT_COVER_ATTACHED, 4100u);
    d = liuqin_osk_step(&pol, &ev);
    assert(d.action == LIUQIN_OSK_ACTION_NONE && d.cover_attached &&
           d.override_lock == LIUQIN_OSK_OVERRIDE_NONE);

    ev = mk_osk_evt(LIUQIN_OSK_EVT_COVER_DETACHED, 4200u);
    (void)liuqin_osk_step(&pol, &ev);
    ev = mk_osk_evt(LIUQIN_OSK_EVT_TOUCH_INPUT, 4500u); /* auto-settles detach (300ms >= 150ms) and shows */
    d = liuqin_osk_step(&pol, &ev);
    assert(d.action == LIUQIN_OSK_ACTION_SHOW && d.osk_visible);

    /* 7. Cover attach while OSK visible -> immediate HIDE. */
    ev = mk_osk_evt(LIUQIN_OSK_EVT_COVER_ATTACHED, 4600u);
    d = liuqin_osk_step(&pol, &ev);
    assert(d.action == LIUQIN_OSK_ACTION_HIDE && !d.osk_visible && d.cover_attached);

    /* 8. User override lock (USER_SHOWN): manually opening OSK while keyboard attached resists auto-hide. */
    ev = mk_osk_evt(LIUQIN_OSK_EVT_USER_SHOW, 4700u);
    d = liuqin_osk_step(&pol, &ev);
    assert(d.action == LIUQIN_OSK_ACTION_NONE && d.osk_visible &&
           d.override_lock == LIUQIN_OSK_OVERRIDE_USER_SHOWN);

    ev = mk_osk_evt(LIUQIN_OSK_EVT_HW_KEY_PRESS, 4800u);
    d = liuqin_osk_step(&pol, &ev);
    assert(d.action == LIUQIN_OSK_ACTION_NONE && d.osk_visible);

    ev = mk_osk_evt(LIUQIN_OSK_EVT_CLEAR_OVERRIDE, 4850u);
    d = liuqin_osk_step(&pol, &ev);
    assert(d.override_lock == LIUQIN_OSK_OVERRIDE_NONE);

    ev = mk_osk_evt(LIUQIN_OSK_EVT_HW_KEY_PRESS, 4900u);
    d = liuqin_osk_step(&pol, &ev);
    assert(d.action == LIUQIN_OSK_ACTION_HIDE && !d.osk_visible);

    /* 9. External Bluetooth/USB keyboard hides OSK and blocks touch-show until disconnected. */
    ev = mk_osk_evt(LIUQIN_OSK_EVT_COVER_DETACHED, 5000u);
    (void)liuqin_osk_step(&pol, &ev);
    ev = mk_osk_evt(LIUQIN_OSK_EVT_TOUCH_INPUT, 5400u);
    d = liuqin_osk_step(&pol, &ev);
    assert(d.action == LIUQIN_OSK_ACTION_SHOW && d.osk_visible);

    ev = mk_osk_evt(LIUQIN_OSK_EVT_EXT_KBD_CHANGED, 5500u);
    ev.external_kbd_count = 1u;
    d = liuqin_osk_step(&pol, &ev);
    assert(d.action == LIUQIN_OSK_ACTION_HIDE && !d.osk_visible && d.has_physical_keyboard);

    ev = mk_osk_evt(LIUQIN_OSK_EVT_TOUCH_INPUT, 6000u);
    d = liuqin_osk_step(&pol, &ev);
    assert(d.action == LIUQIN_OSK_ACTION_NONE && !d.osk_visible);

    ev = mk_osk_evt(LIUQIN_OSK_EVT_EXT_KBD_CHANGED, 6100u);
    ev.external_kbd_count = 0u;
    d = liuqin_osk_step(&pol, &ev);
    assert(d.action == LIUQIN_OSK_ACTION_NONE && !d.has_physical_keyboard);

    ev = mk_osk_evt(LIUQIN_OSK_EVT_TOUCH_INPUT, 6200u);
    d = liuqin_osk_step(&pol, &ev);
    assert(d.action == LIUQIN_OSK_ACTION_SHOW && d.osk_visible);

    /* 10. Switch Control active prevents any SHOW/HIDE interference. */
    ev = mk_osk_evt(LIUQIN_OSK_EVT_SWITCH_CONTROL, 6300u);
    ev.switch_control_active = true;
    (void)liuqin_osk_step(&pol, &ev);
    ev = mk_osk_evt(LIUQIN_OSK_EVT_COVER_ATTACHED, 6400u);
    d = liuqin_osk_step(&pol, &ev);
    assert(d.action == LIUQIN_OSK_ACTION_NONE && d.osk_visible);

    /* 11. HID device classification helpers. */
    assert(!liuqin_osk_is_external_keyboard(0x15d9u, 0x00a3u, 0x01u, 0x06u, "ShengKeyboardCover", "I2C", "Xiaomi Keyboard"));
    assert(!liuqin_osk_is_external_keyboard(0x15d9u, 0x00a4u, 0x01u, 0x02u, "ShengKeyboardCover", "I2C", "Xiaomi Pad 6 Pro Touch"));
    assert(!liuqin_osk_is_external_keyboard(0x05acu, 0x024fu, 0x01u, 0x06u, "IOHIDUserDevice", "Virtual", "Virtual Keyboard"));
    assert(liuqin_osk_is_external_keyboard(0x046du, 0xb342u, 0x01u, 0x06u, "IOBluetoothHIDDriver", "Bluetooth", "Logitech K380"));
    assert(liuqin_osk_is_touch_or_stylus(0x15d9u, 0x00a4u, 0x01u, 0x02u, "Xiaomi Pad 6 Pro Touch"));
    assert(liuqin_osk_is_touch_or_stylus(0x1234u, 0x5678u, 0x0du, 0x02u, "Stylus"));
    assert(!liuqin_osk_is_touch_or_stylus(0x046du, 0xb342u, 0x01u, 0x06u, "Logitech K380"));

    /* 12. Symmetric attach_debounce_ms + immediate-show LoginWindow mode (require_touch_to_show=false). */
    LiuqinOskConfig lw_cfg;
    liuqin_osk_default_config(&lw_cfg);
    lw_cfg.attach_debounce_ms = 50u;
    lw_cfg.detach_debounce_ms = 50u;
    lw_cfg.require_touch_to_show = false;
    liuqin_osk_init(&pol, &lw_cfg);

    ev = mk_osk_evt(LIUQIN_OSK_EVT_INIT, 0u);
    ev.cover_attached = false;
    ev.osk_visible = false;
    d = liuqin_osk_step(&pol, &ev);
    assert(d.action == LIUQIN_OSK_ACTION_SHOW && d.osk_visible);

    /* Attach glitch (< 50ms) cancelled by detach -> OSK stays visible. */
    ev = mk_osk_evt(LIUQIN_OSK_EVT_COVER_ATTACHED, 100u);
    d = liuqin_osk_step(&pol, &ev);
    assert(d.action == LIUQIN_OSK_ACTION_NONE && d.next_timer_ms == 50u && d.osk_visible);
    ev = mk_osk_evt(LIUQIN_OSK_EVT_COVER_DETACHED, 120u);
    d = liuqin_osk_step(&pol, &ev);
    assert(d.action == LIUQIN_OSK_ACTION_NONE && d.next_timer_ms == 0u && d.osk_visible);

    /* Genuine attach settles at +50ms -> HIDE. */
    ev = mk_osk_evt(LIUQIN_OSK_EVT_COVER_ATTACHED, 200u);
    (void)liuqin_osk_step(&pol, &ev);
    ev = mk_osk_evt(LIUQIN_OSK_EVT_TICK, 250u);
    d = liuqin_osk_step(&pol, &ev);
    assert(d.action == LIUQIN_OSK_ACTION_HIDE && !d.osk_visible && d.cover_attached);
}

static void test_edge_cases_and_config_options(void)
{
    /* 1. Dropped hybrid continuation recovers cleanly after timeout without getting stuck. */
    Wn8030Trackpad tp;
    wn8030_tp_init(&tp, NULL);
    Wn8030GestureOutput out;

    uint8_t p1[WN8030_TP_REPORT_BYTES];
    memset(p1, 0, sizeof(p1));
    p1[0] = WN8030_TP_REPORT_ID; p1[20] = 4u;
    put_wire_slot(p1, 0u, 0x07u, 1u, 500u, 500u);
    put_wire_slot(p1, 1u, 0x07u, 2u, 800u, 500u);
    put_wire_slot(p1, 2u, 0x07u, 3u, 1100u, 500u);
    assert(!wn8030_tp_process_raw_report(&tp, p1, 100u, &out));
    assert(tp.hybrid_pending);

    /* 50ms later (> 30ms timeout), a normal 1-finger report arrives and works cleanly. */
    memset(p1, 0, sizeof(p1));
    p1[0] = WN8030_TP_REPORT_ID; p1[20] = 1u;
    put_wire_slot(p1, 0u, 0x07u, 7u, 600u, 600u);
    assert(!wn8030_tp_process_raw_report(&tp, p1, 150u, &out));
    assert(!tp.hybrid_pending && tp.prev_count == 1u);

    /* 2. Duplicate contact IDs deduplicated & out-of-bounds coords clamped cleanly. */
    Wn8030TrackpadFrame f = mk_empty_frame(0u);
    add_contact(&f, 9u, 9999u, 8888u, true, true);
    add_contact(&f, 9u, 100u, 100u, true, true); /* duplicate id=9 ignored */
    assert(!wn8030_tp_process_frame(&tp, &f, 200u, &out));
    assert(tp.prev_count == 1u && tp.prev[0].x == WN8030_TP_X_MAX && tp.prev[0].y == WN8030_TP_Y_MAX);

    /* 3. wn8030_tp_reset preserves config while clearing active session & buttons. */
    wn8030_tp_reset(&tp);
    assert(tp.prev_count == 0u && !tp.session_active && tp.cfg.palm_reject_ms == WN8030_TP_DEFAULT_PALM_REJECT_MS);

    /* 4. tap_to_click=false and palm_reject_ms=0 disable tap clicks & typing suppression. */
    Wn8030TrackpadConfig cfg;
    wn8030_tp_default_config(&cfg);
    cfg.tap_to_click = false;
    cfg.palm_reject_ms = 0u;
    wn8030_tp_init(&tp, &cfg);
    wn8030_tp_notify_key_press(&tp, 500u);
    assert(!wn8030_tp_is_palm_suppressed(&tp, 510u));

    f = mk_empty_frame(0u);
    add_contact(&f, 1u, 1000u, 1000u, true, true);
    assert(!wn8030_tp_process_frame(&tp, &f, 510u, &out));
    f = mk_empty_frame(0u);
    add_contact(&f, 1u, 1010u, 1000u, true, true); /* small 10-count move after 25ms settle */
    assert(wn8030_tp_process_frame(&tp, &f, 535u, &out));
    assert(out.has_pointer && out.dx == 5 && out.dy == 0);
    f = mk_empty_frame(0u);
    assert(!wn8030_tp_process_frame(&tp, &f, 550u, &out));
    assert(out.tap_click_buttons == 0u);

    /* 5. Non-monotonic timestamp never underflows or crashes. */
    f = mk_empty_frame(0u);
    add_contact(&f, 1u, 500u, 500u, true, true);
    assert(!wn8030_tp_process_frame(&tp, &f, 100u, &out));
    f = mk_empty_frame(0u);
    assert(!wn8030_tp_process_frame(&tp, &f, 50u, &out));
}

int main(void)
{
    test_tap_vs_move_vs_drag();
    test_palm_rejection_while_typing();
    test_two_finger_scroll_and_right_click();
    test_three_finger_gestures();
    test_four_and_five_finger_pinch_spread_and_wire_reports();
    test_osk_policy_state_machine();
    test_edge_cases_and_config_options();
#ifdef __cplusplus
    puts("PASS[C++17]: Wn8030Trackpad gestures/palm-reject/hybrid-PTP + liuqin_osk_policy state machine");
#else
    puts("PASS[C11]: Wn8030Trackpad gestures/palm-reject/hybrid-PTP + liuqin_osk_policy state machine");
#endif
    return 0;
}
'''

KERNEL_SYNTAX_CHECK_SRC = r'''
#include "Wn8030Trackpad.h"
int kernel_header_check(Wn8030Trackpad *tp, const uint8_t rep[WN8030_TP_REPORT_BYTES], uint64_t ms)
{
    Wn8030GestureOutput out;
    return wn8030_tp_process_report(tp, rep, ms, &out) ? 1 : 0;
}
'''


def verify_launchagent_plist() -> None:
    plist_path = OSK_DIR / 'com.unixnu.liuqin.osk.plist'
    data = plistlib.loads(plist_path.read_bytes())
    assert data['Label'] == 'com.unixnu.liuqin.osk', data
    assert data['ProgramArguments'] == ['/usr/local/libexec/liuqin-osk-daemon'], data
    assert data['LimitLoadToSessionType'] == ['LoginWindow', 'Aqua'], data
    assert data['RunAtLoad'] is True, data
    assert data['KeepAlive'] == {'SuccessfulExit': False}, data


def main() -> int:
    verify_launchagent_plist()

    with tempfile.TemporaryDirectory(prefix='liuqin-trackpad-test-') as tmp:
        root = Path(tmp)
        wn8030_obj = root / 'Wn8030.o'
        subprocess.run(
            [
                'cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', '-g',
                f'-I{INPUT_DIR}',
                '-c', str(INPUT_DIR / 'Wn8030.c'),
                '-o', str(wn8030_obj),
            ],
            check=True,
        )

        # 1. C11 ASAN/UBSAN harness
        src_c = root / 'test_trackpad.c'
        exe_c = root / 'test_trackpad_c11'
        src_c.write_text(SHARED_TEST_SRC, encoding='utf-8')
        subprocess.run(
            [
                'cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-Wpedantic',
                '-fsanitize=address,undefined', '-g',
                f'-I{INPUT_DIR}', f'-I{OSK_DIR}',
                str(src_c), str(wn8030_obj),
                '-o', str(exe_c),
            ],
            check=True,
        )
        subprocess.run([str(exe_c)], check=True)

        # 2. C++17 ASAN/UBSAN harness
        src_cpp = root / 'test_trackpad.cpp'
        exe_cpp = root / 'test_trackpad_cpp17'
        src_cpp.write_text(SHARED_TEST_SRC, encoding='utf-8')
        subprocess.run(
            [
                'c++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-Wpedantic',
                '-fsanitize=address,undefined', '-g',
                f'-I{INPUT_DIR}', f'-I{OSK_DIR}',
                str(src_cpp), str(wn8030_obj),
                '-o', str(exe_cpp),
            ],
            check=True,
        )
        subprocess.run([str(exe_cpp)], check=True)

        # 3. Host build & selftest + simulation of liuqin_osk_daemon.c
        exe_daemon = root / 'liuqin_osk_daemon'
        subprocess.run(
            [
                'cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', '-g',
                f'-I{OSK_DIR}',
                str(OSK_DIR / 'liuqin_osk_daemon.c'),
                '-o', str(exe_daemon),
            ],
            check=True,
        )
        subprocess.run([str(exe_daemon), '--selftest'], check=True)
        sim_out = subprocess.check_output(
            [str(exe_daemon), '--simulate'],
            input='detach 1000\ntouch 1200\ndismiss 1300\ntouch 1500\nattach 1600\n',
            text=True,
        )
        assert '1200 SHOW detached-touch-input' in sim_out, sim_out
        assert '1500 NONE user-override-hidden' in sim_out, sim_out

        # 4. Clang freestanding C11 & C++17 (-fno-exceptions -fno-rtti) kernel-header compatibility check
        if shutil.which('clang') and shutil.which('clang++'):
            kchk_c = root / 'kchk.c'
            kchk_cpp = root / 'kchk.cpp'
            kchk_c.write_text(KERNEL_SYNTAX_CHECK_SRC, encoding='utf-8')
            kchk_cpp.write_text(KERNEL_SYNTAX_CHECK_SRC, encoding='utf-8')
            subprocess.run(
                [
                    'clang', '-std=c11', '-ffreestanding', '-Wall', '-Wextra', '-Werror',
                    '-Wconversion', '-Wsign-conversion', '-Wshadow',
                    f'-I{INPUT_DIR}', '-c', str(kchk_c), '-o', str(root / 'kchk_c.o'),
                ],
                check=True,
            )
            subprocess.run(
                [
                    'clang++', '-std=c++17', '-ffreestanding', '-fno-exceptions', '-fno-rtti',
                    '-Wall', '-Wextra', '-Werror', '-Wconversion', '-Wsign-conversion', '-Wshadow',
                    f'-I{INPUT_DIR}', '-c', str(kchk_cpp), '-o', str(root / 'kchk_cpp.o'),
                ],
                check=True,
            )
            subprocess.run(
                [
                    'clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-Wconversion', '-Wsign-conversion', '-Wshadow',
                    f'-I{OSK_DIR}', '-c', str(OSK_DIR / 'liuqin_osk_daemon.c'),
                    '-o', str(root / 'osk_daemon_clang.o'),
                ],
                check=True,
            )
            print('PASS[clang-freestanding]: Wn8030Trackpad.h + liuqin_osk_policy.h + liuqin_osk_daemon.c clean under -Wconversion -Wshadow')

    print('PASS: all WN8030 trackpad gesture + liuqin OSK daemon & plist checks succeeded')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
