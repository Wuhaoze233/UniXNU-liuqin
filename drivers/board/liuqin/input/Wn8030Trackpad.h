/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Deterministic multi-finger trackpad gesture engine for the Xiaomi Pad 6 Pro
 * (liuqin) Nanosic WN8030 magnetic keyboard cover.
 *
 * Pure C11 / C++17 header-only implementation:
 *   - Zero dynamic allocation, zero libc/STL dependencies, zero floating point
 *     (safe for arm64e XNU -mkernel and host clang/gcc -Wall -Wextra -Werror).
 *   - Tracks up to 5 contacts (native 3-slot 21-byte Report 0x19 packets plus
 *     HID Precision Touchpad hybrid multi-packet reassembly when contact count
 *     exceeds 3, or direct structured 5-contact frames).
 *   - Supports:
 *       * Contact-count settle & lift debounce without cursor jumps
 *       * Typing palm-rejection suppression window (default 250 ms after any
 *         non-modifier WN8030 Report 0x05 key press; modifiers alone do not block)
 *       * 1-finger move, tap-to-click (displacement + duration threshold), and
 *         physical click-and-drag (including 2-finger clickpad drag)
 *       * 2-finger smooth vertical/horizontal scroll with natural-scroll toggle
 *         and fractional remainder accumulator, plus 2-finger tap right-click
 *       * 3-finger macOS swipe gestures (Mission Control, App Expose, Space
 *         Left/Right) and 4/5-finger pinch/spread gestures (Launchpad, Show
 *         Desktop) with axis hysteresis and one-shot latching per stroke.
 *
 * Canonical coordinate system inside Wn8030TrackpadFrame:
 *   X in [0, 2879] left -> right; Y in [0, 1799] top (hinge) -> bottom (user).
 *   wn8030_tp_process_report() accepts a 21-byte Report 0x19 already processed
 *   by wn8030_touchpad_report() (where Y grows upward toward the hinge), matching
 *   KeyboardCover.cpp directly. wn8030_tp_process_raw_report() accepts a raw
 *   wire 21-byte Report 0x19 (where Y grows downward and palms may still have
 *   tip=1, confidence=0).
 */
#ifndef WN8030_TRACKPAD_H
#define WN8030_TRACKPAD_H

#include <stddef.h>
#include <stdint.h>
#ifndef __cplusplus
#include <stdbool.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Geometry and HID report constants matching Wn8030.h and KeyboardCover.cpp. */
#define WN8030_TP_MAX_CONTACTS 5u
#define WN8030_TP_WIRE_SLOTS 3u
#define WN8030_TP_X_MAX 2879u
#define WN8030_TP_Y_MAX 1799u
#define WN8030_TP_REPORT_ID 0x19u
#define WN8030_TP_REPORT_BYTES 21u
#define WN8030_TP_POINTER_ID 0x1au
#define WN8030_TP_POINTER_BYTES 8u
#define WN8030_TP_KEYBOARD_ID 0x05u
#define WN8030_TP_KEYBOARD_BYTES 9u

/* Touchpad contact flag bits in Report 0x19. */
#define WN8030_TP_FLAG_TIP 0x01u
#define WN8030_TP_FLAG_IN_RANGE 0x02u
#define WN8030_TP_FLAG_CONFIDENCE 0x04u

/* Pointer button bitmask (Report 0x1a byte 1). */
#define WN8030_TP_BTN_LEFT 0x01u
#define WN8030_TP_BTN_RIGHT 0x02u

/* USB HID Keyboard modifier bitmask (Report 0x05 byte 1). */
#define WN8030_HID_MOD_NONE 0x00u
#define WN8030_HID_MOD_LCTRL 0x01u
#define WN8030_HID_MOD_LSHIFT 0x02u
#define WN8030_HID_MOD_LALT 0x04u
#define WN8030_HID_MOD_LGUI 0x08u

/* USB HID Keyboard Usage Page 0x07 keycodes (Report 0x05 bytes 3..8). */
#define WN8030_HID_KEY_NONE 0x00u
#define WN8030_HID_KEY_F3 0x3cu
#define WN8030_HID_KEY_F4 0x3du
#define WN8030_HID_KEY_F11 0x44u
#define WN8030_HID_KEY_RIGHT 0x4fu
#define WN8030_HID_KEY_LEFT 0x50u
#define WN8030_HID_KEY_DOWN 0x51u
#define WN8030_HID_KEY_UP 0x52u

/* Default tuning parameters (~26.2 counts/mm on the 11-inch cover touchpad). */
#define WN8030_TP_DEFAULT_PALM_REJECT_MS 250u
#define WN8030_TP_DEFAULT_TAP_MAX_MS 200u
#define WN8030_TP_DEFAULT_TAP_MAX_MOVE 36
#define WN8030_TP_DEFAULT_SETTLE_DEBOUNCE_MS 20u
#define WN8030_TP_DEFAULT_LIFT_DEBOUNCE_MS 40u
#define WN8030_TP_DEFAULT_POINTER_DIVISOR 2
#define WN8030_TP_DEFAULT_SCROLL_COUNTS 48
#define WN8030_TP_DEFAULT_SWIPE3_THRESHOLD 220
#define WN8030_TP_DEFAULT_PINCH4_THRESHOLD 180
#define WN8030_TP_HYBRID_TIMEOUT_MS 30u

typedef enum {
    WN8030_GESTURE_NONE = 0,
    WN8030_GESTURE_MISSION_CONTROL = 1, /* 3-finger swipe up    -> Ctrl + Up    */
    WN8030_GESTURE_APP_EXPOSE = 2,      /* 3-finger swipe down  -> Ctrl + Down  */
    WN8030_GESTURE_SPACE_RIGHT = 3,     /* 3-finger swipe left  -> Ctrl + Right */
    WN8030_GESTURE_SPACE_LEFT = 4,      /* 3-finger swipe right -> Ctrl + Left  */
    WN8030_GESTURE_LAUNCHPAD = 5,       /* 4/5-finger pinch in  -> F4           */
    WN8030_GESTURE_SHOW_DESKTOP = 6     /* 4/5-finger spread    -> F11          */
} Wn8030GestureAction;

typedef struct {
    uint8_t modifiers;
    uint8_t keycode;
} Wn8030HidShortcut;

typedef struct {
    uint32_t palm_reject_ms;      /* suppression window after non-modifier key press (0 = off) */
    uint32_t tap_max_ms;          /* max contact duration for 1/2-finger tap-to-click */
    int32_t tap_max_move;         /* max octant displacement for tap vs move */
    uint32_t settle_debounce_ms;  /* contact-count arrival settle debounce window */
    uint32_t lift_debounce_ms;    /* suppression window after dropping >=2 fingers -> 1 */
    int32_t pointer_divisor;      /* raw counts per HID pointer unit (default 2) */
    int32_t scroll_counts;        /* raw counts per HID wheel step (default 48) */
    int32_t swipe3_threshold;     /* 3-finger swipe distance threshold */
    int32_t pinch4_threshold;     /* 4/5-finger mean-radius delta for pinch/spread */
    bool natural_scroll;          /* true: macOS natural scrolling direction */
    bool tap_to_click;            /* true: enable 1-finger left & 2-finger right tap */
    Wn8030HidShortcut mission_control;
    Wn8030HidShortcut app_expose;
    Wn8030HidShortcut space_right;
    Wn8030HidShortcut space_left;
    Wn8030HidShortcut launchpad;
    Wn8030HidShortcut show_desktop;
} Wn8030TrackpadConfig;

typedef struct {
    uint8_t id;
    uint16_t x;       /* 0..WN8030_TP_X_MAX (left -> right) */
    uint16_t y;       /* 0..WN8030_TP_Y_MAX (top -> bottom) */
    bool tip;         /* finger contacting surface */
    bool in_range;
    bool confidence;  /* false marks hardware-detected palm */
} Wn8030TrackpadContact;

typedef struct {
    Wn8030TrackpadContact contacts[WN8030_TP_MAX_CONTACTS];
    uint8_t count;    /* valid entries in contacts[] (0..WN8030_TP_MAX_CONTACTS) */
    uint8_t buttons;  /* physical switch bitmask (bit 0 = clickpad/left, bit 1 = right) */
} Wn8030TrackpadFrame;

typedef struct {
    bool has_pointer;          /* emit Report 0x1a with buttons/dx/dy/wheel_y/wheel_x */
    uint8_t buttons;           /* held pointer button bitmask */
    int16_t dx;                /* relative X delta (+ right) */
    int16_t dy;                /* relative Y delta (+ down) */
    int8_t wheel_y;            /* vertical wheel step */
    int8_t wheel_x;            /* horizontal pan step */
    uint8_t tap_click_buttons; /* one-shot tap click mask (LEFT/RIGHT): press then release */
    Wn8030GestureAction gesture;
    uint8_t shortcut_modifiers;
    uint8_t shortcut_keycode;
    bool suppressed_by_palm;   /* true if active contacts were suppressed by typing window */
} Wn8030GestureOutput;

typedef struct {
    Wn8030TrackpadConfig cfg;

    /* Active contact tracking. */
    Wn8030TrackpadContact prev[WN8030_TP_MAX_CONTACTS];
    uint8_t prev_count;
    int32_t prev_cx;
    int32_t prev_cy;

    /* Fractional accumulators for pointer & scroll. */
    int32_t move_rem_x;
    int32_t move_rem_y;
    int32_t scroll_rem_x;
    int32_t scroll_rem_y;

    /* Touch session / tap / debounce state. */
    uint64_t session_down_ms;
    uint64_t count_change_ms;
    uint64_t lift_suppress_until_ms;
    int32_t tap_origin_x;
    int32_t tap_origin_y;
    uint8_t session_max_fingers;
    bool session_active;
    bool move_active;
    bool scroll_active;
    bool tap_cancelled;

    /* Physical clickpad state. */
    uint8_t last_buttons;
    uint8_t phys_latched_btn; /* button latched when physical switch went down */

    /* 3-finger & 4/5-finger gesture anchors and one-shot latch. */
    bool gesture_locked;      /* latched once a 3/4/5-finger gesture fires until all lift */
    bool g3_armed;
    int32_t g3_anchor_x;
    int32_t g3_anchor_y;
    bool g4_armed;
    int32_t g4_anchor_spread;

    /* Typing palm rejection state. */
    uint64_t last_key_ms;
    bool has_key_event;
    uint8_t last_kbd_keys[6];

    /* Hybrid multi-packet Report 0x19 reassembly (>3 contacts across 2 packets). */
    Wn8030TrackpadFrame hybrid_buf;
    uint64_t hybrid_ts_ms;
    uint8_t hybrid_expected;
    bool hybrid_pending;
} Wn8030Trackpad;

/* Internal pure-integer helpers. */
static inline void wn8030_tp_zero_bytes(void *dst, size_t n)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; ++i) {
        p[i] = 0u;
    }
}

static inline int32_t wn8030_tp_abs32(int32_t v)
{
    return v < 0 ? -v : v;
}

/* Fast integer Euclidean approximation: max(|dx|,|dy|) + min(|dx|,|dy|)/2 (~4% error, monotonic). */
static inline int32_t wn8030_tp_octant_dist(int32_t dx, int32_t dy)
{
    const int32_t ax = wn8030_tp_abs32(dx);
    const int32_t ay = wn8030_tp_abs32(dy);
    return ax >= ay ? (ax + (ay / 2)) : (ay + (ax / 2));
}

static inline uint64_t wn8030_tp_elapsed(uint64_t now_ms, uint64_t since_ms)
{
    return now_ms >= since_ms ? (now_ms - since_ms) : 0u;
}

static inline int32_t wn8030_tp_take_steps(int32_t *pending, int32_t unit, int32_t limit)
{
    if (unit <= 0) {
        unit = 1;
    }
    int32_t steps = *pending / unit;
    if (steps > limit) {
        steps = limit;
    } else if (steps < -limit) {
        steps = -limit;
    }
    *pending -= steps * unit;
    return steps;
}

static inline void wn8030_tp_default_config(Wn8030TrackpadConfig *cfg)
{
    if (!cfg) {
        return;
    }
    wn8030_tp_zero_bytes(cfg, sizeof(*cfg));
    cfg->palm_reject_ms = WN8030_TP_DEFAULT_PALM_REJECT_MS;
    cfg->tap_max_ms = WN8030_TP_DEFAULT_TAP_MAX_MS;
    cfg->tap_max_move = WN8030_TP_DEFAULT_TAP_MAX_MOVE;
    cfg->settle_debounce_ms = WN8030_TP_DEFAULT_SETTLE_DEBOUNCE_MS;
    cfg->lift_debounce_ms = WN8030_TP_DEFAULT_LIFT_DEBOUNCE_MS;
    cfg->pointer_divisor = WN8030_TP_DEFAULT_POINTER_DIVISOR;
    cfg->scroll_counts = WN8030_TP_DEFAULT_SCROLL_COUNTS;
    cfg->swipe3_threshold = WN8030_TP_DEFAULT_SWIPE3_THRESHOLD;
    cfg->pinch4_threshold = WN8030_TP_DEFAULT_PINCH4_THRESHOLD;
    cfg->natural_scroll = true;
    cfg->tap_to_click = true;

    cfg->mission_control.modifiers = WN8030_HID_MOD_LCTRL;
    cfg->mission_control.keycode = WN8030_HID_KEY_UP;
    cfg->app_expose.modifiers = WN8030_HID_MOD_LCTRL;
    cfg->app_expose.keycode = WN8030_HID_KEY_DOWN;
    cfg->space_right.modifiers = WN8030_HID_MOD_LCTRL;
    cfg->space_right.keycode = WN8030_HID_KEY_RIGHT;
    cfg->space_left.modifiers = WN8030_HID_MOD_LCTRL;
    cfg->space_left.keycode = WN8030_HID_KEY_LEFT;
    cfg->launchpad.modifiers = WN8030_HID_MOD_NONE;
    cfg->launchpad.keycode = WN8030_HID_KEY_F4;
    cfg->show_desktop.modifiers = WN8030_HID_MOD_NONE;
    cfg->show_desktop.keycode = WN8030_HID_KEY_F11;
}

static inline void wn8030_tp_reset(Wn8030Trackpad *tp)
{
    if (!tp) {
        return;
    }
    Wn8030TrackpadConfig saved = tp->cfg;
    wn8030_tp_zero_bytes(tp, sizeof(*tp));
    tp->cfg = saved;
}

static inline void wn8030_tp_init(Wn8030Trackpad *tp, const Wn8030TrackpadConfig *cfg)
{
    if (!tp) {
        return;
    }
    wn8030_tp_zero_bytes(tp, sizeof(*tp));
    if (cfg) {
        tp->cfg = *cfg;
    } else {
        wn8030_tp_default_config(&tp->cfg);
    }
    if (tp->cfg.pointer_divisor <= 0) {
        tp->cfg.pointer_divisor = WN8030_TP_DEFAULT_POINTER_DIVISOR;
    }
    if (tp->cfg.scroll_counts <= 0) {
        tp->cfg.scroll_counts = WN8030_TP_DEFAULT_SCROLL_COUNTS;
    }
}

/* Records a non-modifier hardware key press timestamp for palm rejection. */
static inline void wn8030_tp_notify_key_press(Wn8030Trackpad *tp, uint64_t now_ms)
{
    if (!tp) {
        return;
    }
    tp->last_key_ms = now_ms;
    tp->has_key_event = true;
}

/* Inspects a 9-byte WN8030 Report 0x05 keyboard report; refreshes the palm-rejection
 * window ONLY when a new non-modifier key (usage >= 0x04) is pressed.
 * Modifier-only presses (Cmd/Shift/Ctrl/Alt) return false so Cmd+Click works freely. */
static inline bool wn8030_tp_notify_key_report(
    Wn8030Trackpad *tp,
    const uint8_t kbd[WN8030_TP_KEYBOARD_BYTES],
    uint64_t now_ms)
{
    if (!tp || !kbd || kbd[0] != WN8030_TP_KEYBOARD_ID) {
        return false;
    }
    bool new_key = false;
    for (uint32_t i = 0; i < 6u; ++i) {
        const uint8_t code = kbd[3u + i];
        if (code < 0x04u) {
            continue;
        }
        bool was_down = false;
        for (uint32_t j = 0; j < 6u; ++j) {
            if (tp->last_kbd_keys[j] == code) {
                was_down = true;
                break;
            }
        }
        if (!was_down) {
            new_key = true;
        }
    }
    for (uint32_t i = 0; i < 6u; ++i) {
        tp->last_kbd_keys[i] = kbd[3u + i];
    }
    if (new_key) {
        wn8030_tp_notify_key_press(tp, now_ms);
    }
    return new_key;
}

static inline bool wn8030_tp_is_palm_suppressed(const Wn8030Trackpad *tp, uint64_t now_ms)
{
    if (!tp || tp->cfg.palm_reject_ms == 0u || !tp->has_key_event) {
        return false;
    }
    if (now_ms < tp->last_key_ms) {
        return false;
    }
    return (now_ms - tp->last_key_ms) < (uint64_t)tp->cfg.palm_reject_ms;
}

static inline void wn8030_tp_emit_gesture(
    const Wn8030Trackpad *tp,
    Wn8030GestureAction action,
    Wn8030GestureOutput *out)
{
    Wn8030HidShortcut sc;
    sc.modifiers = WN8030_HID_MOD_NONE;
    sc.keycode = WN8030_HID_KEY_NONE;
    switch (action) {
    case WN8030_GESTURE_MISSION_CONTROL: sc = tp->cfg.mission_control; break;
    case WN8030_GESTURE_APP_EXPOSE:      sc = tp->cfg.app_expose; break;
    case WN8030_GESTURE_SPACE_RIGHT:     sc = tp->cfg.space_right; break;
    case WN8030_GESTURE_SPACE_LEFT:      sc = tp->cfg.space_left; break;
    case WN8030_GESTURE_LAUNCHPAD:       sc = tp->cfg.launchpad; break;
    case WN8030_GESTURE_SHOW_DESKTOP:    sc = tp->cfg.show_desktop; break;
    case WN8030_GESTURE_NONE:
    default:
        return;
    }
    out->gesture = action;
    out->shortcut_modifiers = sc.modifiers;
    out->shortcut_keycode = sc.keycode;
}

/* Computes average octant distance of active contacts from their centroid. */
static inline int32_t wn8030_tp_compute_spread(
    const Wn8030TrackpadContact *contacts,
    uint8_t count,
    int32_t cx,
    int32_t cy)
{
    if (count == 0u) {
        return 0;
    }
    int32_t sum = 0;
    for (uint8_t i = 0; i < count; ++i) {
        sum += wn8030_tp_octant_dist((int32_t)contacts[i].x - cx, (int32_t)contacts[i].y - cy);
    }
    return sum / (int32_t)count;
}

static inline const Wn8030TrackpadContact *wn8030_tp_find_contact(
    const Wn8030TrackpadContact *list,
    uint8_t count,
    uint8_t id)
{
    for (uint8_t i = 0; i < count; ++i) {
        if (list[i].id == id) {
            return &list[i];
        }
    }
    return NULL;
}

/* Processes one canonical multi-contact frame (up to 5 contacts, top-left origin).
 * Returns true if out contains any actionable pointer delta/button, tap click,
 * or 3/4-finger gesture shortcut. */
static inline bool wn8030_tp_process_frame(
    Wn8030Trackpad *tp,
    const Wn8030TrackpadFrame *frame,
    uint64_t now_ms,
    Wn8030GestureOutput *out)
{
    if (!tp || !frame || !out) {
        return false;
    }
    wn8030_tp_zero_bytes(out, sizeof(*out));

    /* 1. Filter valid touching, confident contacts and deduplicate contact IDs. */
    Wn8030TrackpadContact active[WN8030_TP_MAX_CONTACTS];
    uint8_t count = 0u;
    const uint8_t in_count = frame->count > WN8030_TP_MAX_CONTACTS ? WN8030_TP_MAX_CONTACTS : frame->count;
    for (uint8_t i = 0; i < in_count; ++i) {
        const Wn8030TrackpadContact *c = &frame->contacts[i];
        if (!c->tip || !c->confidence) {
            continue;
        }
        bool dup = false;
        for (uint8_t j = 0; j < count; ++j) {
            if (active[j].id == c->id) {
                dup = true;
                break;
            }
        }
        if (dup) {
            continue;
        }
        Wn8030TrackpadContact clean = *c;
        if (clean.x > WN8030_TP_X_MAX) {
            clean.x = WN8030_TP_X_MAX;
        }
        if (clean.y > WN8030_TP_Y_MAX) {
            clean.y = WN8030_TP_Y_MAX;
        }
        active[count++] = clean;
    }

    int32_t cx = 0;
    int32_t cy = 0;
    if (count > 0u) {
        for (uint8_t i = 0; i < count; ++i) {
            cx += (int32_t)active[i].x;
            cy += (int32_t)active[i].y;
        }
        cx /= (int32_t)count;
        cy /= (int32_t)count;
    }

    /* 2. Physical clickpad button arbitration (latch left vs right on press edge). */
    const uint8_t raw_btn = (uint8_t)(frame->buttons & (WN8030_TP_BTN_LEFT | WN8030_TP_BTN_RIGHT));
    uint8_t phys_btn = 0u;
    if (raw_btn != 0u) {
        if (tp->phys_latched_btn == 0u) {
            if ((raw_btn & WN8030_TP_BTN_RIGHT) != 0u) {
                tp->phys_latched_btn = WN8030_TP_BTN_RIGHT;
            } else {
                tp->phys_latched_btn = count >= 2u ? WN8030_TP_BTN_RIGHT : WN8030_TP_BTN_LEFT;
            }
        }
        phys_btn = tp->phys_latched_btn;
        tp->tap_cancelled = true;
    } else {
        tp->phys_latched_btn = 0u;
    }

    /* 3. Typing palm-rejection suppression (never interrupts an already-held physical drag). */
    const bool palm_suppressed = wn8030_tp_is_palm_suppressed(tp, now_ms) && (phys_btn == 0u) && (tp->last_buttons == 0u);
    if (palm_suppressed) {
        if (count > 0u) {
            out->suppressed_by_palm = true;
        }
        tp->move_rem_x = 0;
        tp->move_rem_y = 0;
        tp->scroll_rem_x = 0;
        tp->scroll_rem_y = 0;
        tp->tap_cancelled = true;
        tp->g3_armed = false;
        tp->g4_armed = false;
        if (count == 0u) {
            tp->session_active = false;
            tp->session_max_fingers = 0u;
            tp->move_active = false;
            tp->scroll_active = false;
            tp->gesture_locked = false;
        } else {
            if (!tp->session_active) {
                tp->session_active = true;
                tp->session_down_ms = now_ms;
                tp->session_max_fingers = count;
            }
            tp->tap_origin_x = cx;
            tp->tap_origin_y = cy;
            tp->count_change_ms = now_ms;
            tp->move_active = false;
            tp->scroll_active = false;
        }
        for (uint8_t i = 0; i < count; ++i) {
            tp->prev[i] = active[i];
        }
        tp->prev_count = count;
        tp->prev_cx = cx;
        tp->prev_cy = cy;
        return false;
    }

    /* 4. Handle touch session lifecycle and contact-count transitions. */
    const bool count_changed = (count != tp->prev_count);
    const bool single_id_changed = (count == 1u && tp->prev_count == 1u && active[0].id != tp->prev[0].id);

    if (count > 0u && !tp->session_active) {
        /* Fresh touchdown: start session. */
        tp->session_active = true;
        tp->session_down_ms = now_ms;
        tp->count_change_ms = now_ms;
        tp->lift_suppress_until_ms = 0u;
        tp->tap_origin_x = cx;
        tp->tap_origin_y = cy;
        tp->session_max_fingers = count;
        tp->move_active = (phys_btn != 0u);
        tp->scroll_active = false;
        tp->tap_cancelled = (phys_btn != 0u) || (count >= 3u);
        tp->gesture_locked = false;
        tp->g3_armed = false;
        tp->g4_armed = false;
        tp->move_rem_x = 0;
        tp->move_rem_y = 0;
        tp->scroll_rem_x = 0;
        tp->scroll_rem_y = 0;
    } else if (count == 0u) {
        /* All fingers lifted: evaluate tap-to-click before clearing session. */
        if (tp->session_active && tp->cfg.tap_to_click && !tp->tap_cancelled &&
            !tp->move_active && !tp->scroll_active && !tp->gesture_locked &&
            phys_btn == 0u && tp->last_buttons == 0u) {
            const uint64_t dur = wn8030_tp_elapsed(now_ms, tp->session_down_ms);
            if (dur <= (uint64_t)tp->cfg.tap_max_ms) {
                if (tp->session_max_fingers == 1u) {
                    out->tap_click_buttons = WN8030_TP_BTN_LEFT;
                } else if (tp->session_max_fingers == 2u) {
                    out->tap_click_buttons = WN8030_TP_BTN_RIGHT;
                }
            }
        }
        tp->session_active = false;
        tp->session_max_fingers = 0u;
        tp->move_active = false;
        tp->scroll_active = false;
        tp->tap_cancelled = false;
        tp->gesture_locked = false;
        tp->g3_armed = false;
        tp->g4_armed = false;
        tp->lift_suppress_until_ms = 0u;
        tp->move_rem_x = 0;
        tp->move_rem_y = 0;
        tp->scroll_rem_x = 0;
        tp->scroll_rem_y = 0;
    } else if (count_changed || single_id_changed) {
        /* Contact count or single-finger ID changed mid-session: re-anchor with zero jump. */
        if (count > tp->session_max_fingers) {
            tp->session_max_fingers = count;
        }
        if (count >= 3u || single_id_changed) {
            tp->tap_cancelled = true;
        }
        if (single_id_changed) {
            tp->tap_origin_x = cx;
            tp->tap_origin_y = cy;
        }
        if (tp->prev_count >= 2u && count == 1u && phys_btn == 0u) {
            /* Lift debounce when dropping from multi-finger to 1 finger. */
            tp->lift_suppress_until_ms = now_ms + (uint64_t)tp->cfg.lift_debounce_ms;
            tp->move_active = false;
        }
        if (count == 2u && tp->prev_count < 2u) {
            /* Entering 2-finger mode: anchor tap origin to 2-finger centroid. */
            tp->tap_origin_x = cx;
            tp->tap_origin_y = cy;
            tp->move_active = false;
        }
        tp->count_change_ms = now_ms;
        tp->move_rem_x = 0;
        tp->move_rem_y = 0;
        tp->scroll_rem_x = 0;
        tp->scroll_rem_y = 0;
        if (count != 3u) {
            tp->g3_armed = false;
        }
        if (count < 4u) {
            tp->g4_armed = false;
        }
    }

    /* 5. Mode dispatch when contacts are present. */
    if (count > 0u) {
        if (phys_btn == WN8030_TP_BTN_LEFT && count <= 2u && !tp->gesture_locked) {
            /* Physical click-and-drag: 1-finger move OR 2-finger clickpad drag
             * (track whichever finger moved more while thumb holds clickpad). */
            int32_t ddx = 0;
            int32_t ddy = 0;
            if (!count_changed && !single_id_changed) {
                if (count == 1u) {
                    ddx = cx - tp->prev_cx;
                    ddy = cy - tp->prev_cy;
                } else {
                    int32_t best_dist = -1;
                    for (uint8_t i = 0; i < count; ++i) {
                        const Wn8030TrackpadContact *p = wn8030_tp_find_contact(tp->prev, tp->prev_count, active[i].id);
                        if (!p) {
                            continue;
                        }
                        const int32_t cdx = (int32_t)active[i].x - (int32_t)p->x;
                        const int32_t cdy = (int32_t)active[i].y - (int32_t)p->y;
                        const int32_t dist = wn8030_tp_octant_dist(cdx, cdy);
                        if (dist > best_dist) {
                            best_dist = dist;
                            ddx = cdx;
                            ddy = cdy;
                        }
                    }
                }
                tp->move_rem_x += ddx;
                tp->move_rem_y += ddy;
            }
        } else if (tp->gesture_locked) {
            /* Suppress motion/scroll/gestures until all fingers lift. */
        } else if (count >= 4u) {
            /* 4-finger / 5-finger pinch (Launchpad) & spread (Show Desktop). */
            const int32_t spread = wn8030_tp_compute_spread(active, count, cx, cy);
            if (!tp->g4_armed) {
                tp->g4_armed = true;
                tp->g4_anchor_spread = spread;
            } else {
                const int32_t delta_spread = spread - tp->g4_anchor_spread;
                if (delta_spread <= -tp->cfg.pinch4_threshold) {
                    wn8030_tp_emit_gesture(tp, WN8030_GESTURE_LAUNCHPAD, out);
                    tp->gesture_locked = true;
                } else if (delta_spread >= tp->cfg.pinch4_threshold) {
                    wn8030_tp_emit_gesture(tp, WN8030_GESTURE_SHOW_DESKTOP, out);
                    tp->gesture_locked = true;
                }
            }
        } else if (count == 3u) {
            /* 3-finger swipes: Mission Control (up), App Expose (down),
             * Space Right (left swipe), Space Left (right swipe). */
            if (!tp->g3_armed) {
                tp->g3_armed = true;
                tp->g3_anchor_x = cx;
                tp->g3_anchor_y = cy;
            } else {
                const int32_t tdx = cx - tp->g3_anchor_x;
                const int32_t tdy = cy - tp->g3_anchor_y;
                const int32_t ax = wn8030_tp_abs32(tdx);
                const int32_t ay = wn8030_tp_abs32(tdy);
                /* 3:2 dominant-axis ratio prevents diagonal misfires. */
                if (ay >= tp->cfg.swipe3_threshold && (ay * 2) >= (ax * 3)) {
                    wn8030_tp_emit_gesture(
                        tp,
                        tdy < 0 ? WN8030_GESTURE_MISSION_CONTROL : WN8030_GESTURE_APP_EXPOSE,
                        out);
                    tp->gesture_locked = true;
                } else if (ax >= tp->cfg.swipe3_threshold && (ax * 2) >= (ay * 3)) {
                    wn8030_tp_emit_gesture(
                        tp,
                        tdx < 0 ? WN8030_GESTURE_SPACE_RIGHT : WN8030_GESTURE_SPACE_LEFT,
                        out);
                    tp->gesture_locked = true;
                }
            }
        } else if (count == 2u) {
            /* 2-finger smooth vertical/horizontal scroll + 2-finger tap tracking. */
            if (!count_changed) {
                const int32_t dx = cx - tp->prev_cx;
                const int32_t dy = cy - tp->prev_cy;
                const int32_t dist = wn8030_tp_octant_dist(cx - tp->tap_origin_x, cy - tp->tap_origin_y);
                if (dist >= tp->cfg.tap_max_move) {
                    tp->tap_cancelled = true;
                }
                if (tp->cfg.natural_scroll) {
                    tp->scroll_rem_x += dx;
                    tp->scroll_rem_y -= dy;
                } else {
                    tp->scroll_rem_x -= dx;
                    tp->scroll_rem_y += dy;
                }
            }
        } else if (count == 1u) {
            /* 1-finger move vs tap-to-click with arrival settle & post-lift debounce. */
            const bool lift_debouncing = (tp->lift_suppress_until_ms != 0u && now_ms < tp->lift_suppress_until_ms);
            if (!count_changed && !single_id_changed && !lift_debouncing) {
                const uint64_t age = wn8030_tp_elapsed(now_ms, tp->session_down_ms);
                const uint64_t since_chg = wn8030_tp_elapsed(now_ms, tp->count_change_ms);
                const int32_t total_dx = cx - tp->tap_origin_x;
                const int32_t total_dy = cy - tp->tap_origin_y;
                const int32_t dist = wn8030_tp_octant_dist(total_dx, total_dy);

                if (!tp->move_active) {
                    if (dist >= tp->cfg.tap_max_move) {
                        tp->move_active = true;
                        tp->tap_cancelled = true;
                        /* Emit accumulated displacement from touchdown smoothly. */
                        tp->move_rem_x += total_dx;
                        tp->move_rem_y += total_dy;
                    } else if ((tp->tap_cancelled || !tp->cfg.tap_to_click) &&
                               since_chg >= (uint64_t)tp->cfg.settle_debounce_ms) {
                        tp->move_active = true;
                        tp->move_rem_x += (cx - tp->prev_cx);
                        tp->move_rem_y += (cy - tp->prev_cy);
                    } else if (age > (uint64_t)tp->cfg.tap_max_ms) {
                        tp->tap_cancelled = true;
                        tp->move_active = true;
                        tp->move_rem_x += (cx - tp->prev_cx);
                        tp->move_rem_y += (cy - tp->prev_cy);
                    }
                } else {
                    tp->move_rem_x += (cx - tp->prev_cx);
                    tp->move_rem_y += (cy - tp->prev_cy);
                }
            } else if (lift_debouncing) {
                /* Re-anchor while lift debounce holds so cursor does not jump when it expires. */
                tp->tap_origin_x = cx;
                tp->tap_origin_y = cy;
            }
        }
    }

    /* 6. Drain fractional accumulators into HID pointer output. */
    const int32_t mx = wn8030_tp_take_steps(&tp->move_rem_x, tp->cfg.pointer_divisor, 32767);
    const int32_t my = wn8030_tp_take_steps(&tp->move_rem_y, tp->cfg.pointer_divisor, 32767);
    const int32_t sy = wn8030_tp_take_steps(&tp->scroll_rem_y, tp->cfg.scroll_counts, 127);
    const int32_t sx = wn8030_tp_take_steps(&tp->scroll_rem_x, tp->cfg.scroll_counts, 127);

    if (sx != 0 || sy != 0) {
        tp->scroll_active = true;
        tp->tap_cancelled = true;
    }

    const bool btn_changed = (phys_btn != tp->last_buttons);
    if (mx != 0 || my != 0 || sx != 0 || sy != 0 || btn_changed) {
        out->has_pointer = true;
        out->buttons = phys_btn;
        out->dx = (int16_t)mx;
        out->dy = (int16_t)my;
        out->wheel_y = (int8_t)sy;
        out->wheel_x = (int8_t)sx;
        tp->last_buttons = phys_btn;
    } else {
        out->buttons = tp->last_buttons;
    }

    /* 7. Snapshot current contacts for next frame. */
    for (uint8_t i = 0; i < count; ++i) {
        tp->prev[i] = active[i];
    }
    tp->prev_count = count;
    tp->prev_cx = cx;
    tp->prev_cy = cy;

    return out->has_pointer || out->tap_click_buttons != 0u || out->gesture != WN8030_GESTURE_NONE;
}

/* Decodes a 21-byte WN8030 Report 0x19 into up to 3 contacts.
 * If y_upward is true (wn8030_touchpad_report()-processed buffer), Y is inverted back
 * to canonical top-to-bottom screen coordinates (0=hinge .. 1799=user). */
static inline uint8_t wn8030_tp_decode_slots(
    const uint8_t report[WN8030_TP_REPORT_BYTES],
    bool y_upward,
    Wn8030TrackpadContact out_slots[WN8030_TP_WIRE_SLOTS])
{
    uint8_t n = 0u;
    for (uint32_t i = 0; i < WN8030_TP_WIRE_SLOTS; ++i) {
        const uint8_t *p = report + 2u + 6u * i;
        const uint8_t flags = p[0];
        if ((flags & WN8030_TP_FLAG_TIP) == 0u) {
            continue;
        }
        uint32_t x = (uint32_t)p[2] | ((uint32_t)p[3] << 8);
        uint32_t y = (uint32_t)p[4] | ((uint32_t)p[5] << 8);
        if (x > WN8030_TP_X_MAX) {
            x = WN8030_TP_X_MAX;
        }
        if (y > WN8030_TP_Y_MAX) {
            y = WN8030_TP_Y_MAX;
        }
        if (y_upward) {
            y = WN8030_TP_Y_MAX - y;
        }
        out_slots[n].id = p[1];
        out_slots[n].x = (uint16_t)x;
        out_slots[n].y = (uint16_t)y;
        out_slots[n].tip = true;
        out_slots[n].in_range = (flags & WN8030_TP_FLAG_IN_RANGE) != 0u;
        out_slots[n].confidence = (flags & WN8030_TP_FLAG_CONFIDENCE) != 0u;
        ++n;
    }
    return n;
}

/* Shared 21-byte Report 0x19 path with HID PTP hybrid multi-packet reassembly
 * (when report[20] > 3, buffers packet 1 and merges the following report[20]==0
 * continuation packet to form a complete 4- or 5-contact frame). */
static inline bool wn8030_tp_process_report_ex(
    Wn8030Trackpad *tp,
    const uint8_t report[WN8030_TP_REPORT_BYTES],
    uint64_t now_ms,
    bool y_upward,
    Wn8030GestureOutput *out)
{
    if (!tp || !report || !out || report[0] != WN8030_TP_REPORT_ID) {
        return false;
    }
    wn8030_tp_zero_bytes(out, sizeof(*out));

    Wn8030TrackpadContact slots[WN8030_TP_WIRE_SLOTS];
    const uint8_t slot_n = wn8030_tp_decode_slots(report, y_upward, slots);
    const uint8_t scan_count = report[20];
    const uint8_t buttons = (uint8_t)(report[1] & (WN8030_TP_BTN_LEFT | WN8030_TP_BTN_RIGHT));

    /* Discard expired hybrid fragment if continuation was dropped. */
    if (tp->hybrid_pending && wn8030_tp_elapsed(now_ms, tp->hybrid_ts_ms) > WN8030_TP_HYBRID_TIMEOUT_MS) {
        tp->hybrid_pending = false;
        tp->hybrid_expected = 0u;
    }

    if (tp->hybrid_pending && scan_count == 0u) {
        /* Continuation packet for a >3-finger hybrid scan. */
        for (uint8_t i = 0; i < slot_n && tp->hybrid_buf.count < tp->hybrid_expected &&
                            tp->hybrid_buf.count < WN8030_TP_MAX_CONTACTS; ++i) {
            tp->hybrid_buf.contacts[tp->hybrid_buf.count++] = slots[i];
        }
        tp->hybrid_buf.buttons |= buttons;
        if (tp->hybrid_buf.count >= tp->hybrid_expected || tp->hybrid_buf.count >= WN8030_TP_MAX_CONTACTS ||
            slot_n < WN8030_TP_WIRE_SLOTS) {
            Wn8030TrackpadFrame merged = tp->hybrid_buf;
            tp->hybrid_pending = false;
            tp->hybrid_expected = 0u;
            return wn8030_tp_process_frame(tp, &merged, now_ms, out);
        }
        return false;
    }

    /* Fresh packet supersedes any stale hybrid partial scan. */
    tp->hybrid_pending = false;
    tp->hybrid_expected = 0u;

    if (scan_count > WN8030_TP_WIRE_SLOTS) {
        wn8030_tp_zero_bytes(&tp->hybrid_buf, sizeof(tp->hybrid_buf));
        tp->hybrid_buf.buttons = buttons;
        for (uint8_t i = 0; i < slot_n; ++i) {
            tp->hybrid_buf.contacts[tp->hybrid_buf.count++] = slots[i];
        }
        tp->hybrid_expected = scan_count > WN8030_TP_MAX_CONTACTS ? WN8030_TP_MAX_CONTACTS : scan_count;
        tp->hybrid_ts_ms = now_ms;
        tp->hybrid_pending = true;
        return false;
    }

    Wn8030TrackpadFrame frame;
    wn8030_tp_zero_bytes(&frame, sizeof(frame));
    frame.buttons = buttons;
    for (uint8_t i = 0; i < slot_n; ++i) {
        frame.contacts[frame.count++] = slots[i];
    }
    return wn8030_tp_process_frame(tp, &frame, now_ms, out);
}

/* Processes a 21-byte Report 0x19 already processed by wn8030_touchpad_report()
 * (Y growing upward, matching KeyboardCover.cpp's submit() input). */
static inline bool wn8030_tp_process_report(
    Wn8030Trackpad *tp,
    const uint8_t report[WN8030_TP_REPORT_BYTES],
    uint64_t now_ms,
    Wn8030GestureOutput *out)
{
    return wn8030_tp_process_report_ex(tp, report, now_ms, true, out);
}

/* Processes a raw wire 21-byte Report 0x19 directly from WN8030 (Y growing downward). */
static inline bool wn8030_tp_process_raw_report(
    Wn8030Trackpad *tp,
    const uint8_t report[WN8030_TP_REPORT_BYTES],
    uint64_t now_ms,
    Wn8030GestureOutput *out)
{
    return wn8030_tp_process_report_ex(tp, report, now_ms, false, out);
}

/* Encodes an 8-byte HID pointer report (Report ID 0x1a) when out->has_pointer is true.
 * Returns WN8030_TP_POINTER_BYTES (8) if encoded, 0 otherwise. */
static inline uint32_t wn8030_tp_encode_pointer_report(
    const Wn8030GestureOutput *out,
    uint8_t report[WN8030_TP_POINTER_BYTES])
{
    if (!out || !report || !out->has_pointer) {
        return 0u;
    }
    const uint16_t ux = (uint16_t)out->dx;
    const uint16_t uy = (uint16_t)out->dy;
    report[0] = WN8030_TP_POINTER_ID;
    report[1] = (uint8_t)(out->buttons & (WN8030_TP_BTN_LEFT | WN8030_TP_BTN_RIGHT));
    report[2] = (uint8_t)(ux & 0xffu);
    report[3] = (uint8_t)(ux >> 8);
    report[4] = (uint8_t)(uy & 0xffu);
    report[5] = (uint8_t)(uy >> 8);
    report[6] = (uint8_t)out->wheel_y;
    report[7] = (uint8_t)out->wheel_x;
    return WN8030_TP_POINTER_BYTES;
}

/* Encodes press + release 8-byte HID pointer reports (Report ID 0x1a) for a one-shot
 * synthesized tap-to-click. Returns true if out->tap_click_buttons != 0. */
static inline bool wn8030_tp_encode_tap_reports(
    const Wn8030GestureOutput *out,
    uint8_t press_report[WN8030_TP_POINTER_BYTES],
    uint8_t release_report[WN8030_TP_POINTER_BYTES])
{
    if (!out || !press_report || !release_report || out->tap_click_buttons == 0u) {
        return false;
    }
    wn8030_tp_zero_bytes(press_report, WN8030_TP_POINTER_BYTES);
    wn8030_tp_zero_bytes(release_report, WN8030_TP_POINTER_BYTES);
    press_report[0] = WN8030_TP_POINTER_ID;
    press_report[1] = (uint8_t)((out->buttons | out->tap_click_buttons) &
                                (WN8030_TP_BTN_LEFT | WN8030_TP_BTN_RIGHT));
    release_report[0] = WN8030_TP_POINTER_ID;
    release_report[1] = (uint8_t)(out->buttons & (WN8030_TP_BTN_LEFT | WN8030_TP_BTN_RIGHT));
    return true;
}

/* Encodes press + release 9-byte HID keyboard reports (Report ID 0x05) for a one-shot
 * 3-finger or 4/5-finger macOS gesture shortcut. Returns true if a shortcut fired. */
static inline bool wn8030_tp_encode_shortcut_reports(
    const Wn8030GestureOutput *out,
    uint8_t press_report[WN8030_TP_KEYBOARD_BYTES],
    uint8_t release_report[WN8030_TP_KEYBOARD_BYTES])
{
    if (!out || !press_report || !release_report ||
        out->gesture == WN8030_GESTURE_NONE || out->shortcut_keycode == WN8030_HID_KEY_NONE) {
        return false;
    }
    wn8030_tp_zero_bytes(press_report, WN8030_TP_KEYBOARD_BYTES);
    wn8030_tp_zero_bytes(release_report, WN8030_TP_KEYBOARD_BYTES);
    press_report[0] = WN8030_TP_KEYBOARD_ID;
    press_report[1] = out->shortcut_modifiers;
    press_report[3] = out->shortcut_keycode;
    release_report[0] = WN8030_TP_KEYBOARD_ID;
    return true;
}

#ifdef __cplusplus
}
#endif

#endif /* WN8030_TRACKPAD_H */
