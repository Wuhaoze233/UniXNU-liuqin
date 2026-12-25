/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure C11 / C++17 state machine for Xiaomi Pad 6 Pro (liuqin) automatic
 * macOS Accessibility Keyboard (On-Screen Keyboard / OSK) management.
 *
 * Behavior:
 *   - Auto-shows Accessibility Keyboard when the magnetic keyboard cover is
 *     detached (settled past detach_debounce_ms), no external physical USB/BT
 *     keyboard is attached, and touch or Xiaomi Smart Pen 2 input occurs.
 *   - Auto-hides immediately when the magnetic keyboard cover attaches, an
 *     external physical keyboard attaches, or any hardware key press arrives.
 *   - Respects user override lock:
 *       * Manually dismissing OSK while detached sets USER_HIDDEN lock so
 *         subsequent taps/drawing do not pop OSK back up until the user
 *         re-shows it, clears the override, or cycles a physical keyboard.
 *       * Manually enabling OSK while a physical keyboard is attached sets
 *         USER_SHOWN lock so auto-hide does not fight the user.
 *   - Never interferes when macOS Accessibility Switch Control is active.
 *
 * Zero dynamic allocation; host-testable under C11 and C++17 with ASAN/UBSAN.
 */
#ifndef LIUQIN_OSK_POLICY_H
#define LIUQIN_OSK_POLICY_H

#include <stddef.h>
#include <stdint.h>
#ifndef __cplusplus
#include <stdbool.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Xiaomi Pad 6 Pro HID identifiers (matching KeyboardCover.cpp). */
#define LIUQIN_OSK_VENDOR_ID 0x15d9u
#define LIUQIN_OSK_COVER_PRODUCT_ID 0x00a3u
#define LIUQIN_OSK_TOUCH_PRODUCT_ID 0x00a4u

/* USB HID usage pages and usages (matching IOHIDUsageTables.h). */
#define LIUQIN_OSK_HID_PAGE_GENERIC_DESKTOP 0x01u
#define LIUQIN_OSK_HID_USAGE_GD_POINTER 0x01u
#define LIUQIN_OSK_HID_USAGE_GD_MOUSE 0x02u
#define LIUQIN_OSK_HID_USAGE_GD_KEYBOARD 0x06u
#define LIUQIN_OSK_HID_PAGE_DIGITIZER 0x0du
#define LIUQIN_OSK_HID_USAGE_DIG_PEN 0x02u
#define LIUQIN_OSK_HID_USAGE_DIG_TOUCHSCREEN 0x04u

/* Default timing windows (milliseconds). */
#define LIUQIN_OSK_DEFAULT_DETACH_DEBOUNCE_MS 150u
#define LIUQIN_OSK_DEFAULT_ATTACH_DEBOUNCE_MS 0u
#define LIUQIN_OSK_DEFAULT_TOUCH_COOLDOWN_MS 300u

typedef enum {
    LIUQIN_OSK_ACTION_NONE = 0,
    LIUQIN_OSK_ACTION_SHOW = 1,
    LIUQIN_OSK_ACTION_HIDE = 2
} LiuqinOskAction;

typedef enum {
    LIUQIN_OSK_OVERRIDE_NONE = 0,
    LIUQIN_OSK_OVERRIDE_USER_HIDDEN = 1, /* user closed OSK in tablet mode */
    LIUQIN_OSK_OVERRIDE_USER_SHOWN = 2   /* user opened OSK while keyboard attached */
} LiuqinOskOverride;

typedef enum {
    LIUQIN_OSK_EVT_INIT = 0,
    LIUQIN_OSK_EVT_COVER_ATTACHED = 1,
    LIUQIN_OSK_EVT_COVER_DETACHED = 2,
    LIUQIN_OSK_EVT_EXT_KBD_CHANGED = 3,
    LIUQIN_OSK_EVT_TOUCH_INPUT = 4,
    LIUQIN_OSK_EVT_HW_KEY_PRESS = 5,
    LIUQIN_OSK_EVT_USER_DISMISS = 6,
    LIUQIN_OSK_EVT_USER_SHOW = 7,
    LIUQIN_OSK_EVT_CLEAR_OVERRIDE = 8,
    LIUQIN_OSK_EVT_SWITCH_CONTROL = 9,
    LIUQIN_OSK_EVT_TICK = 10
} LiuqinOskEventType;

typedef struct {
    uint32_t detach_debounce_ms; /* Hall/pogo flex debounce before cover counts as detached */
    uint32_t attach_debounce_ms; /* 0 = immediate hide on cover attach */
    uint32_t touch_cooldown_ms;  /* minimum quiet interval after hide before touch re-shows */
    bool require_touch_to_show;  /* true: wait for touch/stylus after detach; false: show immediately */
} LiuqinOskConfig;

typedef struct {
    LiuqinOskEventType type;
    uint64_t now_ms;
    bool cover_attached;         /* used by INIT */
    bool osk_visible;            /* used by INIT */
    bool switch_control_active;  /* used by INIT and SWITCH_CONTROL */
    uint32_t external_kbd_count; /* used by INIT and EXT_KBD_CHANGED */
} LiuqinOskEvent;

typedef struct {
    LiuqinOskAction action;
    bool has_physical_keyboard;
    bool cover_attached;
    bool osk_visible;
    LiuqinOskOverride override_lock;
    uint32_t next_timer_ms;      /* >0 when a debounced transition is pending */
    const char *reason;
} LiuqinOskDecision;

typedef struct {
    LiuqinOskConfig cfg;
    bool initialized;
    bool cover_attached;
    bool cover_pending;
    bool cover_pending_target;
    uint64_t cover_pending_since_ms;
    uint32_t external_kbd_count;
    bool osk_visible;
    bool switch_control_active;
    LiuqinOskOverride override_lock;
    uint64_t last_hide_ms;
    bool has_hidden;
} LiuqinOskPolicy;

static inline void liuqin_osk_zero(void *dst, size_t n)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; ++i) {
        p[i] = 0u;
    }
}

static inline uint64_t liuqin_osk_elapsed(uint64_t now_ms, uint64_t since_ms)
{
    return now_ms >= since_ms ? (now_ms - since_ms) : 0u;
}

static inline bool liuqin_osk_streq(const char *a, const char *b)
{
    if (!a || !b) {
        return false;
    }
    while (*a != '\0' && *b != '\0') {
        if (*a != *b) {
            return false;
        }
        ++a;
        ++b;
    }
    return *a == *b;
}

static inline bool liuqin_osk_contains(const char *haystack, const char *needle)
{
    if (!haystack || !needle || needle[0] == '\0') {
        return false;
    }
    for (size_t i = 0; haystack[i] != '\0'; ++i) {
        size_t j = 0;
        while (needle[j] != '\0' && haystack[i + j] == needle[j]) {
            ++j;
        }
        if (needle[j] == '\0') {
            return true;
        }
    }
    return false;
}

static inline void liuqin_osk_default_config(LiuqinOskConfig *cfg)
{
    if (!cfg) {
        return;
    }
    cfg->detach_debounce_ms = LIUQIN_OSK_DEFAULT_DETACH_DEBOUNCE_MS;
    cfg->attach_debounce_ms = LIUQIN_OSK_DEFAULT_ATTACH_DEBOUNCE_MS;
    cfg->touch_cooldown_ms = LIUQIN_OSK_DEFAULT_TOUCH_COOLDOWN_MS;
    cfg->require_touch_to_show = true;
}

static inline void liuqin_osk_init(LiuqinOskPolicy *p, const LiuqinOskConfig *cfg)
{
    if (!p) {
        return;
    }
    liuqin_osk_zero(p, sizeof(*p));
    if (cfg) {
        p->cfg = *cfg;
    } else {
        liuqin_osk_default_config(&p->cfg);
    }
}

static inline uint32_t liuqin_osk_pending_remaining(const LiuqinOskPolicy *p, uint64_t now_ms)
{
    if (!p || !p->cover_pending) {
        return 0u;
    }
    const uint32_t req = p->cover_pending_target ? p->cfg.attach_debounce_ms : p->cfg.detach_debounce_ms;
    const uint64_t el = liuqin_osk_elapsed(now_ms, p->cover_pending_since_ms);
    if (el >= (uint64_t)req) {
        return 0u;
    }
    return (uint32_t)((uint64_t)req - el);
}

/* Settles any pending cover debounce whose timer has elapsed. Returns true if
 * cover_attached changed as a result. */
static inline bool liuqin_osk_settle_pending(LiuqinOskPolicy *p, uint64_t now_ms)
{
    if (!p || !p->cover_pending) {
        return false;
    }
    const uint32_t req = p->cover_pending_target ? p->cfg.attach_debounce_ms : p->cfg.detach_debounce_ms;
    if (liuqin_osk_elapsed(now_ms, p->cover_pending_since_ms) < (uint64_t)req) {
        return false;
    }
    const bool prev = p->cover_attached;
    p->cover_attached = p->cover_pending_target;
    p->cover_pending = false;
    if (prev != p->cover_attached) {
        if (!p->cover_attached) {
            /* Fresh detach clears any prior override lock to restore tablet auto-OSK. */
            p->override_lock = LIUQIN_OSK_OVERRIDE_NONE;
        } else if (p->override_lock == LIUQIN_OSK_OVERRIDE_USER_HIDDEN) {
            p->override_lock = LIUQIN_OSK_OVERRIDE_NONE;
        }
        return true;
    }
    return false;
}

static inline LiuqinOskDecision liuqin_osk_make_decision(
    const LiuqinOskPolicy *p,
    uint64_t now_ms,
    LiuqinOskAction action,
    const char *reason)
{
    LiuqinOskDecision d;
    d.action = action;
    d.has_physical_keyboard = p->cover_attached || (p->external_kbd_count > 0u);
    d.cover_attached = p->cover_attached;
    d.osk_visible = p->osk_visible;
    d.override_lock = p->override_lock;
    d.next_timer_ms = liuqin_osk_pending_remaining(p, now_ms);
    d.reason = reason;
    return d;
}

static inline LiuqinOskDecision liuqin_osk_step(LiuqinOskPolicy *p, const LiuqinOskEvent *evt)
{
    LiuqinOskDecision empty;
    liuqin_osk_zero(&empty, sizeof(empty));
    empty.reason = "invalid-arg";
    if (!p || !evt) {
        return empty;
    }

    const uint64_t now_ms = evt->now_ms;

    if (evt->type == LIUQIN_OSK_EVT_INIT) {
        p->initialized = true;
        p->cover_attached = evt->cover_attached;
        p->cover_pending = false;
        p->external_kbd_count = evt->external_kbd_count;
        p->osk_visible = evt->osk_visible;
        p->switch_control_active = evt->switch_control_active;
        p->override_lock = LIUQIN_OSK_OVERRIDE_NONE;
        p->has_hidden = false;
        if (p->switch_control_active) {
            return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_NONE, "switch-control-active");
        }
        const bool has_kbd = p->cover_attached || (p->external_kbd_count > 0u);
        if (has_kbd && p->osk_visible) {
            p->osk_visible = false;
            p->last_hide_ms = now_ms;
            p->has_hidden = true;
            return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_HIDE, "startup-keyboard-present");
        }
        if (!has_kbd && !p->osk_visible && !p->cfg.require_touch_to_show) {
            p->osk_visible = true;
            return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_SHOW, "startup-no-keyboard");
        }
        return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_NONE, "startup-idle");
    }

    const bool settled_change = liuqin_osk_settle_pending(p, now_ms);

    switch (evt->type) {
    case LIUQIN_OSK_EVT_COVER_ATTACHED:
        if (p->cover_attached) {
            const bool was_pending = p->cover_pending;
            p->cover_pending = false;
            return liuqin_osk_make_decision(
                p, now_ms, LIUQIN_OSK_ACTION_NONE,
                was_pending ? "detach-glitch-cancelled" : "cover-already-attached");
        }
        if (p->cfg.attach_debounce_ms == 0u) {
            p->cover_attached = true;
            p->cover_pending = false;
            if (p->override_lock == LIUQIN_OSK_OVERRIDE_USER_HIDDEN) {
                p->override_lock = LIUQIN_OSK_OVERRIDE_NONE;
            }
            if (p->switch_control_active) {
                return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_NONE, "switch-control-active");
            }
            if (p->override_lock == LIUQIN_OSK_OVERRIDE_USER_SHOWN) {
                return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_NONE, "user-override-shown");
            }
            if (p->osk_visible) {
                p->osk_visible = false;
                p->last_hide_ms = now_ms;
                p->has_hidden = true;
                return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_HIDE, "cover-attached");
            }
            return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_NONE, "cover-attached-already-hidden");
        }
        if (!p->cover_pending || !p->cover_pending_target) {
            p->cover_pending = true;
            p->cover_pending_target = true;
            p->cover_pending_since_ms = now_ms;
        }
        return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_NONE, "attach-debouncing");

    case LIUQIN_OSK_EVT_COVER_DETACHED:
        if (!p->cover_attached) {
            const bool was_pending = p->cover_pending;
            p->cover_pending = false;
            return liuqin_osk_make_decision(
                p, now_ms, LIUQIN_OSK_ACTION_NONE,
                was_pending ? "attach-glitch-cancelled" : "cover-already-detached");
        }
        if (p->cfg.detach_debounce_ms == 0u) {
            p->cover_attached = false;
            p->cover_pending = false;
            p->override_lock = LIUQIN_OSK_OVERRIDE_NONE;
            if (p->switch_control_active) {
                return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_NONE, "switch-control-active");
            }
            if (!p->cfg.require_touch_to_show && p->external_kbd_count == 0u && !p->osk_visible) {
                p->osk_visible = true;
                return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_SHOW, "cover-detached");
            }
            return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_NONE, "cover-detached-awaiting-touch");
        }
        if (!p->cover_pending || p->cover_pending_target) {
            p->cover_pending = true;
            p->cover_pending_target = false;
            p->cover_pending_since_ms = now_ms;
        }
        return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_NONE, "detach-debouncing");

    case LIUQIN_OSK_EVT_TICK:
        if (p->cover_pending) {
            return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_NONE, "debouncing");
        }
        if (settled_change) {
            if (p->switch_control_active) {
                return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_NONE, "switch-control-active");
            }
            if (p->cover_attached) {
                if (p->override_lock == LIUQIN_OSK_OVERRIDE_USER_SHOWN) {
                    return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_NONE, "user-override-shown");
                }
                if (p->osk_visible) {
                    p->osk_visible = false;
                    p->last_hide_ms = now_ms;
                    p->has_hidden = true;
                    return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_HIDE, "cover-attached-settled");
                }
                return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_NONE, "cover-attached-settled");
            }
            if (!p->cfg.require_touch_to_show && p->external_kbd_count == 0u && !p->osk_visible) {
                p->osk_visible = true;
                return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_SHOW, "cover-detached-settled");
            }
            return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_NONE, "cover-detached-settled");
        }
        return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_NONE, "tick-idle");

    case LIUQIN_OSK_EVT_TOUCH_INPUT:
        if (p->switch_control_active) {
            return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_NONE, "switch-control-active");
        }
        if (p->cover_pending) {
            return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_NONE, "cover-debouncing");
        }
        if (p->cover_attached || p->external_kbd_count > 0u) {
            return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_NONE, "keyboard-present");
        }
        if (p->override_lock == LIUQIN_OSK_OVERRIDE_USER_HIDDEN) {
            return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_NONE, "user-override-hidden");
        }
        if (p->osk_visible) {
            return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_NONE, "already-visible");
        }
        if (p->has_hidden && p->cfg.touch_cooldown_ms > 0u &&
            liuqin_osk_elapsed(now_ms, p->last_hide_ms) < (uint64_t)p->cfg.touch_cooldown_ms) {
            return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_NONE, "touch-cooldown");
        }
        p->osk_visible = true;
        return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_SHOW, "detached-touch-input");

    case LIUQIN_OSK_EVT_HW_KEY_PRESS:
        if (p->switch_control_active) {
            return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_NONE, "switch-control-active");
        }
        if (p->override_lock == LIUQIN_OSK_OVERRIDE_USER_SHOWN) {
            return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_NONE, "user-override-shown");
        }
        p->last_hide_ms = now_ms;
        p->has_hidden = true;
        if (p->osk_visible) {
            p->osk_visible = false;
            return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_HIDE, "hardware-key-press");
        }
        return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_NONE, "hardware-key-already-hidden");

    case LIUQIN_OSK_EVT_EXT_KBD_CHANGED: {
        const uint32_t prev_ext = p->external_kbd_count;
        p->external_kbd_count = evt->external_kbd_count;
        if (prev_ext > 0u && p->external_kbd_count == 0u && !p->cover_attached) {
            p->override_lock = LIUQIN_OSK_OVERRIDE_NONE;
        }
        if (p->switch_control_active) {
            return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_NONE, "switch-control-active");
        }
        if (p->external_kbd_count > 0u) {
            if (p->override_lock == LIUQIN_OSK_OVERRIDE_USER_SHOWN) {
                return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_NONE, "user-override-shown");
            }
            if (p->osk_visible) {
                p->osk_visible = false;
                p->last_hide_ms = now_ms;
                p->has_hidden = true;
                return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_HIDE, "external-keyboard-attached");
            }
            return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_NONE, "external-keyboard-present");
        }
        if (!p->cover_attached && !p->cfg.require_touch_to_show && !p->osk_visible &&
            p->override_lock != LIUQIN_OSK_OVERRIDE_USER_HIDDEN) {
            p->osk_visible = true;
            return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_SHOW, "external-keyboard-removed");
        }
        return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_NONE, "external-keyboard-removed");
    }

    case LIUQIN_OSK_EVT_USER_DISMISS:
        p->osk_visible = false;
        p->last_hide_ms = now_ms;
        p->has_hidden = true;
        if (!p->cover_attached && p->external_kbd_count == 0u) {
            p->override_lock = LIUQIN_OSK_OVERRIDE_USER_HIDDEN;
        } else {
            p->override_lock = LIUQIN_OSK_OVERRIDE_NONE;
        }
        return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_NONE, "user-dismissed");

    case LIUQIN_OSK_EVT_USER_SHOW:
        p->osk_visible = true;
        if (p->cover_attached || p->external_kbd_count > 0u) {
            p->override_lock = LIUQIN_OSK_OVERRIDE_USER_SHOWN;
        } else {
            p->override_lock = LIUQIN_OSK_OVERRIDE_NONE;
        }
        return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_NONE, "user-shown");

    case LIUQIN_OSK_EVT_CLEAR_OVERRIDE:
        p->override_lock = LIUQIN_OSK_OVERRIDE_NONE;
        return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_NONE, "override-cleared");

    case LIUQIN_OSK_EVT_SWITCH_CONTROL:
        p->switch_control_active = evt->switch_control_active;
        return liuqin_osk_make_decision(
            p, now_ms, LIUQIN_OSK_ACTION_NONE,
            p->switch_control_active ? "switch-control-enabled" : "switch-control-disabled");

    case LIUQIN_OSK_EVT_INIT:
    default:
        return liuqin_osk_make_decision(p, now_ms, LIUQIN_OSK_ACTION_NONE, "unknown-event");
    }
}

/* Classifies an IOHIDDevice as an external physical keyboard (USB/Bluetooth),
 * excluding the built-in Xiaomi magnetic cover, touch/stylus HID device, and
 * virtual/synthetic HID keyboard devices. */
static inline bool liuqin_osk_is_external_keyboard(
    uint32_t vendor_id,
    uint32_t product_id,
    uint32_t primary_usage_page,
    uint32_t primary_usage,
    const char *io_class,
    const char *transport,
    const char *product)
{
    if (primary_usage_page != LIUQIN_OSK_HID_PAGE_GENERIC_DESKTOP ||
        primary_usage != LIUQIN_OSK_HID_USAGE_GD_KEYBOARD) {
        return false;
    }
    if (vendor_id == LIUQIN_OSK_VENDOR_ID &&
        (product_id == LIUQIN_OSK_COVER_PRODUCT_ID || product_id == LIUQIN_OSK_TOUCH_PRODUCT_ID)) {
        return false;
    }
    if (liuqin_osk_streq(io_class, "ShengKeyboardCover") ||
        liuqin_osk_streq(io_class, "IOHIDUserDevice")) {
        return false;
    }
    if (liuqin_osk_contains(transport, "Virtual") ||
        liuqin_osk_streq(product, "Xiaomi Keyboard") ||
        liuqin_osk_streq(product, "Xiaomi Pad 6 Pro Touch") ||
        liuqin_osk_contains(product, "Virtual")) {
        return false;
    }
    return true;
}

/* Classifies an IOHIDDevice as the liuqin touchscreen or Xiaomi Smart Pen 2 digitizer. */
static inline bool liuqin_osk_is_touch_or_stylus(
    uint32_t vendor_id,
    uint32_t product_id,
    uint32_t primary_usage_page,
    uint32_t primary_usage,
    const char *product)
{
    if (vendor_id == LIUQIN_OSK_VENDOR_ID && product_id == LIUQIN_OSK_TOUCH_PRODUCT_ID) {
        return true;
    }
    if (liuqin_osk_streq(product, "Xiaomi Pad 6 Pro Touch")) {
        return true;
    }
    if (primary_usage_page == LIUQIN_OSK_HID_PAGE_DIGITIZER &&
        (primary_usage == LIUQIN_OSK_HID_USAGE_DIG_PEN ||
         primary_usage == LIUQIN_OSK_HID_USAGE_DIG_TOUCHSCREEN)) {
        return true;
    }
    return false;
}

#ifdef __cplusplus
}
#endif

#endif /* LIUQIN_OSK_POLICY_H */
