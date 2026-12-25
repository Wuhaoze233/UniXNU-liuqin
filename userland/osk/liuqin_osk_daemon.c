/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* liuqin-osk-daemon: event-driven macOS LaunchAgent that automatically shows
 * macOS Accessibility Keyboard (On-Screen Keyboard) on Xiaomi Pad 6 Pro
 * (liuqin) when the Nanosic WN8030 magnetic keyboard cover is detached and
 * touchscreen or Xiaomi Smart Pen 2 input arrives, and hides it immediately
 * when the cover attaches, an external keyboard connects, or a hardware key
 * is pressed.
 *
 * macOS build:
 *   clang -std=c11 -O2 -Wall -Wextra -Werror \
 *         -framework CoreFoundation -framework IOKit \
 *         liuqin_osk_daemon.c -o liuqin-osk-daemon
 *
 * Linux host build (policy simulation / selftest):
 *   cc -std=c11 -Wall -Wextra -Werror liuqin_osk_daemon.c -o liuqin-osk-host
 */
#include "liuqin_osk_policy.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __APPLE__

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/hid/IOHIDKeys.h>
#include <IOKit/hid/IOHIDManager.h>
#include <IOKit/hid/IOHIDUsageTables.h>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <os/log.h>
#include <stdarg.h>
#include <unistd.h>

_Static_assert(LIUQIN_OSK_HID_PAGE_GENERIC_DESKTOP == kHIDPage_GenericDesktop &&
                   LIUQIN_OSK_HID_USAGE_GD_KEYBOARD == kHIDUsage_GD_Keyboard &&
                   LIUQIN_OSK_HID_PAGE_DIGITIZER == kHIDPage_Digitizer,
               "liuqin_osk_policy.h HID usage constants must match IOHIDUsageTables.h");

#define LIUQIN_OSK_APP_ID "com.unixnu.liuqin.osk"
#define LIUQIN_OSK_COVER_CLASS "ShengKeyboardCover"
#define LIUQIN_OSK_ATTACH_PROP_PRIMARY "liuqin-keyboard-attached"
#define LIUQIN_OSK_ATTACH_PROP_ALT "KeyboardAttached"
#define LIUQIN_OSK_UA_CHANGED \
    CFSTR("UniversalAccessDomainAssistiveControlSettingsDidChangeNotification")

typedef Boolean (*UABoolGetFn)(void);
typedef void (*UAVirtualKeyboardSetFn)(Boolean enabled,
                                       Boolean dwell,
                                       Boolean startStopAssistiveControl,
                                       Boolean startStopDwell);

typedef struct {
    bool ready;
    const char *library;
    UABoolGetFn is_enabled;
    UAVirtualKeyboardSetFn set_enabled;
    UABoolGetFn switch_control_enabled;
    UABoolGetFn outside_login_window;
    char error[160];
} UaBackend;

typedef struct {
    uint64_t reg_id;
    uint32_t vendor_id;
    uint32_t product_id;
    uint32_t primary_usage_page;
    uint32_t primary_usage;
    char io_class[128];
    char transport[64];
    char product[128];
} HidDeviceMeta;

enum { kMaxExternalKeyboards = 32 };

static os_log_t g_log = NULL;
static bool g_stderr = false;
static bool g_running = false;
static bool g_applying_ua = false;
static UaBackend g_ua;
static LiuqinOskPolicy g_policy;

static IONotificationPortRef g_notify_port = NULL;
static io_iterator_t g_cover_match_iter = 0;
static io_service_t g_cover_service = 0;
static io_object_t g_cover_interest = 0;
static bool g_cover_attached = false;

static io_iterator_t g_hid_match_iter = 0;
static io_iterator_t g_hid_term_iter = 0;
static HidDeviceMeta g_externals[kMaxExternalKeyboards];
static uint32_t g_external_count = 0u;

static IOHIDManagerRef g_hid_mgr = NULL;
static CFRunLoopTimerRef g_debounce_timer = NULL;
static mach_timebase_info_data_t g_timebase;

static uint64_t monotonic_ms(void)
{
    if (g_timebase.denom == 0u) {
        mach_timebase_info(&g_timebase);
        if (g_timebase.denom == 0u) {
            g_timebase.numer = 1u;
            g_timebase.denom = 1u;
        }
    }
    const uint64_t ticks = mach_absolute_time();
    const uint64_t ns = (ticks / (uint64_t)g_timebase.denom) * (uint64_t)g_timebase.numer +
                        ((ticks % (uint64_t)g_timebase.denom) * (uint64_t)g_timebase.numer) /
                            (uint64_t)g_timebase.denom;
    return ns / 1000000ULL;
}

static void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void note(const char *fmt, ...)
{
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (g_log) {
        os_log(g_log, "%{public}s", line);
    }
    if (g_stderr) {
        fprintf(stderr, "liuqin-osk: %s\n", line);
    }
}

static const char *action_name(LiuqinOskAction act)
{
    switch (act) {
    case LIUQIN_OSK_ACTION_SHOW: return "show";
    case LIUQIN_OSK_ACTION_HIDE: return "hide";
    case LIUQIN_OSK_ACTION_NONE:
    default: return "none";
    }
}

static bool load_ua_backend(void)
{
    static const char *const kLibs[] = {
        "/System/Library/PrivateFrameworks/UniversalAccess.framework/Frameworks/"
        "UniversalAccessCore.framework/UniversalAccessCore",
        "/System/Library/PrivateFrameworks/UniversalAccess.framework/UniversalAccess",
        "/usr/lib/libUniversalAccess.dylib",
    };
    memset(&g_ua, 0, sizeof(g_ua));
    for (size_t i = 0; i < sizeof(kLibs) / sizeof(kLibs[0]); ++i) {
        void *handle = dlopen(kLibs[i], RTLD_LAZY | RTLD_LOCAL);
        if (!handle) {
            continue;
        }
        UABoolGetFn is_en = (UABoolGetFn)dlsym(handle, "UAVirtualKeyboardIsEnabled");
        UAVirtualKeyboardSetFn set_en = (UAVirtualKeyboardSetFn)dlsym(handle, "UAVirtualKeyboardSetEnabled");
        if (!is_en || !set_en) {
            continue;
        }
        g_ua.ready = true;
        g_ua.library = kLibs[i];
        g_ua.is_enabled = is_en;
        g_ua.set_enabled = set_en;
        g_ua.switch_control_enabled = (UABoolGetFn)dlsym(handle, "UASwitchControlIsEnabled");
        g_ua.outside_login_window = (UABoolGetFn)dlsym(handle, "UAIsRunningOutsideLoginWindowSession");
        return true;
    }
    snprintf(g_ua.error, sizeof(g_ua.error),
             "UniversalAccessCore symbols UAVirtualKeyboardIsEnabled/SetEnabled unavailable");
    return false;
}

static const char *session_name(void)
{
    if (!g_ua.outside_login_window) {
        return "unknown";
    }
    return g_ua.outside_login_window() ? "aqua" : "loginwindow";
}

static bool read_bool_prop(io_service_t svc, CFStringRef key, bool *out)
{
    if (!svc || !out) {
        return false;
    }
    CFTypeRef v = IORegistryEntryCreateCFProperty(svc, key, kCFAllocatorDefault, 0);
    bool ok = false;
    if (v) {
        if (CFGetTypeID(v) == CFBooleanGetTypeID()) {
            *out = CFBooleanGetValue((CFBooleanRef)v) != false;
            ok = true;
        } else if (CFGetTypeID(v) == CFNumberGetTypeID()) {
            long n = 0;
            if (CFNumberGetValue((CFNumberRef)v, kCFNumberLongType, &n)) {
                *out = (n != 0);
                ok = true;
            }
        }
        CFRelease(v);
    }
    return ok;
}

static bool read_u32_prop(io_service_t svc, CFStringRef key, uint32_t *out)
{
    if (!svc || !out) {
        return false;
    }
    CFTypeRef v = IORegistryEntryCreateCFProperty(svc, key, kCFAllocatorDefault, 0);
    bool ok = false;
    if (v) {
        if (CFGetTypeID(v) == CFNumberGetTypeID()) {
            long long n = 0;
            if (CFNumberGetValue((CFNumberRef)v, kCFNumberLongLongType, &n) && n >= 0) {
                *out = (uint32_t)n;
                ok = true;
            }
        }
        CFRelease(v);
    }
    return ok;
}

static void read_str_prop(io_service_t svc, CFStringRef key, char *buf, size_t cap)
{
    if (!buf || cap == 0u) {
        return;
    }
    buf[0] = '\0';
    if (!svc) {
        return;
    }
    CFTypeRef v = IORegistryEntryCreateCFProperty(svc, key, kCFAllocatorDefault, 0);
    if (v) {
        if (CFGetTypeID(v) == CFStringGetTypeID()) {
            (void)CFStringGetCString((CFStringRef)v, buf, (CFIndex)cap, kCFStringEncodingUTF8);
        }
        CFRelease(v);
    }
}

static void inspect_hid_service(io_service_t svc, HidDeviceMeta *meta, bool *is_external)
{
    memset(meta, 0, sizeof(*meta));
    IORegistryEntryGetRegistryEntryID(svc, &meta->reg_id);
    io_name_t cls;
    if (IOObjectGetClass(svc, cls) == KERN_SUCCESS) {
        snprintf(meta->io_class, sizeof(meta->io_class), "%s", cls);
    }
    (void)read_u32_prop(svc, CFSTR(kIOHIDVendorIDKey), &meta->vendor_id);
    (void)read_u32_prop(svc, CFSTR(kIOHIDProductIDKey), &meta->product_id);
    (void)read_u32_prop(svc, CFSTR(kIOHIDPrimaryUsagePageKey), &meta->primary_usage_page);
    (void)read_u32_prop(svc, CFSTR(kIOHIDPrimaryUsageKey), &meta->primary_usage);
    read_str_prop(svc, CFSTR(kIOHIDTransportKey), meta->transport, sizeof(meta->transport));
    read_str_prop(svc, CFSTR(kIOHIDProductKey), meta->product, sizeof(meta->product));
    if (is_external) {
        *is_external = liuqin_osk_is_external_keyboard(
            meta->vendor_id, meta->product_id, meta->primary_usage_page, meta->primary_usage,
            meta->io_class, meta->transport, meta->product);
    }
}

static bool add_external_kbd(const HidDeviceMeta *meta)
{
    for (uint32_t i = 0; i < g_external_count; ++i) {
        if (g_externals[i].reg_id == meta->reg_id) {
            return false;
        }
    }
    if (g_external_count >= kMaxExternalKeyboards) {
        return false;
    }
    g_externals[g_external_count++] = *meta;
    return true;
}

static bool remove_external_kbd(uint64_t reg_id, HidDeviceMeta *removed)
{
    for (uint32_t i = 0; i < g_external_count; ++i) {
        if (g_externals[i].reg_id == reg_id) {
            if (removed) {
                *removed = g_externals[i];
            }
            for (uint32_t j = i + 1u; j < g_external_count; ++j) {
                g_externals[j - 1u] = g_externals[j];
            }
            --g_external_count;
            return true;
        }
    }
    return false;
}

static void schedule_debounce_timer(uint32_t delay_ms);

static void apply_decision(const LiuqinOskDecision *d, const char *source)
{
    if (d->next_timer_ms > 0u) {
        schedule_debounce_timer(d->next_timer_ms);
    }
    if (d->action == LIUQIN_OSK_ACTION_NONE) {
        return;
    }
    const bool enable = (d->action == LIUQIN_OSK_ACTION_SHOW);
    note("action=%s reason=%s source=%s cover=%d ext=%u override=%d",
         action_name(d->action), d->reason, source,
         d->cover_attached ? 1 : 0, g_external_count, (int)d->override_lock);
    if (!g_ua.ready) {
        return;
    }
    g_applying_ua = true;
    g_ua.set_enabled(enable ? true : false, false, true, false);
    g_applying_ua = false;
}

static void dispatch_policy_event(const LiuqinOskEvent *evt, const char *source)
{
    const LiuqinOskDecision d = liuqin_osk_step(&g_policy, evt);
    apply_decision(&d, source);
}

static void debounce_timer_cb(CFRunLoopTimerRef timer, void *info)
{
    (void)timer;
    (void)info;
    if (g_debounce_timer) {
        CFRunLoopTimerInvalidate(g_debounce_timer);
        CFRelease(g_debounce_timer);
        g_debounce_timer = NULL;
    }
    LiuqinOskEvent evt;
    memset(&evt, 0, sizeof(evt));
    evt.type = LIUQIN_OSK_EVT_TICK;
    evt.now_ms = monotonic_ms();
    dispatch_policy_event(&evt, "debounce-timer");
}

static void schedule_debounce_timer(uint32_t delay_ms)
{
    if (g_debounce_timer) {
        CFRunLoopTimerInvalidate(g_debounce_timer);
        CFRelease(g_debounce_timer);
        g_debounce_timer = NULL;
    }
    const CFAbsoluteTime fire = CFAbsoluteTimeGetCurrent() + ((double)delay_ms / 1000.0) + 0.005;
    g_debounce_timer = CFRunLoopTimerCreate(kCFAllocatorDefault, fire, 0.0, 0, 0, debounce_timer_cb, NULL);
    if (g_debounce_timer) {
        CFRunLoopAddTimer(CFRunLoopGetMain(), g_debounce_timer, kCFRunLoopCommonModes);
    }
}

static bool read_cover_attached(io_service_t svc, bool *out)
{
    if (read_bool_prop(svc, CFSTR(LIUQIN_OSK_ATTACH_PROP_PRIMARY), out)) {
        return true;
    }
    if (read_bool_prop(svc, CFSTR(LIUQIN_OSK_ATTACH_PROP_ALT), out)) {
        return true;
    }
    /* When ShengKeyboardCover is published without an explicit attach property,
     * check its product ID: 0x00a3 is the cover HID device (absent/disabled if detached). */
    uint32_t pid = 0u;
    if (read_u32_prop(svc, CFSTR(kIOHIDProductIDKey), &pid) && pid == LIUQIN_OSK_COVER_PRODUCT_ID) {
        *out = true;
        return true;
    }
    return false;
}

static void handle_cover_state_update(bool attached, const char *source)
{
    if (attached == g_cover_attached && g_running) {
        return;
    }
    g_cover_attached = attached;
    if (!g_running) {
        return;
    }
    LiuqinOskEvent evt;
    memset(&evt, 0, sizeof(evt));
    evt.type = attached ? LIUQIN_OSK_EVT_COVER_ATTACHED : LIUQIN_OSK_EVT_COVER_DETACHED;
    evt.now_ms = monotonic_ms();
    dispatch_policy_event(&evt, source);
}

static void cover_interest_cb(void *ctx, io_service_t service, uint32_t msg_type, void *msg_arg)
{
    (void)ctx;
    (void)msg_arg;
    if (msg_type == kIOMessageServiceIsTerminated) {
        if (g_cover_interest) {
            IOObjectRelease(g_cover_interest);
            g_cover_interest = 0;
        }
        if (g_cover_service) {
            IOObjectRelease(g_cover_service);
            g_cover_service = 0;
        }
        handle_cover_state_update(false, "cover-terminated");
        return;
    }
    if (msg_type == kIOMessageServicePropertyChange) {
        bool attached = g_cover_attached;
        if (read_cover_attached(service, &attached)) {
            handle_cover_state_update(attached, "cover-property");
        }
    }
}

static void drain_cover_iterator(io_iterator_t it)
{
    for (io_service_t s; (s = IOIteratorNext(it)) != 0;) {
        uint32_t pid = 0u;
        if (!read_u32_prop(s, CFSTR(kIOHIDProductIDKey), &pid) || pid != LIUQIN_OSK_COVER_PRODUCT_ID) {
            IOObjectRelease(s);
            continue;
        }
        if (g_cover_service) {
            IOObjectRelease(s);
            continue;
        }
        g_cover_service = s;
        IOServiceAddInterestNotification(g_notify_port, s, kIOGeneralInterest,
                                         cover_interest_cb, NULL, &g_cover_interest);
        bool attached = false;
        (void)read_cover_attached(s, &attached);
        note("watching %s (attached=%d)", LIUQIN_OSK_COVER_CLASS, attached ? 1 : 0);
        handle_cover_state_update(attached, "cover-matched");
    }
}

static void cover_matched_cb(void *ctx, io_iterator_t it)
{
    (void)ctx;
    drain_cover_iterator(it);
}

static void drain_hid_matched(io_iterator_t it)
{
    bool changed = false;
    for (io_service_t s; (s = IOIteratorNext(it)) != 0;) {
        HidDeviceMeta meta;
        bool is_ext = false;
        inspect_hid_service(s, &meta, &is_ext);
        IOObjectRelease(s);
        if (is_ext && add_external_kbd(&meta)) {
            note("external keyboard added: reg=%#llx vid=%#06x pid=%#06x product=%s (total=%u)",
                 (unsigned long long)meta.reg_id, meta.vendor_id, meta.product_id,
                 meta.product[0] ? meta.product : "-", g_external_count);
            changed = true;
        }
    }
    if (changed && g_running) {
        LiuqinOskEvent evt;
        memset(&evt, 0, sizeof(evt));
        evt.type = LIUQIN_OSK_EVT_EXT_KBD_CHANGED;
        evt.now_ms = monotonic_ms();
        evt.external_kbd_count = g_external_count;
        dispatch_policy_event(&evt, "hid-added");
    }
}

static void drain_hid_terminated(io_iterator_t it)
{
    bool changed = false;
    for (io_service_t s; (s = IOIteratorNext(it)) != 0;) {
        uint64_t reg_id = 0u;
        IORegistryEntryGetRegistryEntryID(s, &reg_id);
        IOObjectRelease(s);
        HidDeviceMeta removed;
        if (remove_external_kbd(reg_id, &removed)) {
            note("external keyboard removed: reg=%#llx vid=%#06x pid=%#06x (total=%u)",
                 (unsigned long long)removed.reg_id, removed.vendor_id, removed.product_id,
                 g_external_count);
            changed = true;
        }
    }
    if (changed && g_running) {
        LiuqinOskEvent evt;
        memset(&evt, 0, sizeof(evt));
        evt.type = LIUQIN_OSK_EVT_EXT_KBD_CHANGED;
        evt.now_ms = monotonic_ms();
        evt.external_kbd_count = g_external_count;
        dispatch_policy_event(&evt, "hid-removed");
    }
}

static void hid_matched_cb(void *ctx, io_iterator_t it)
{
    (void)ctx;
    drain_hid_matched(it);
}

static void hid_terminated_cb(void *ctx, io_iterator_t it)
{
    (void)ctx;
    drain_hid_terminated(it);
}

static uint32_t dev_u32_prop(IOHIDDeviceRef dev, CFStringRef key)
{
    CFTypeRef v = IOHIDDeviceGetProperty(dev, key);
    if (v && CFGetTypeID(v) == CFNumberGetTypeID()) {
        long long n = 0;
        if (CFNumberGetValue((CFNumberRef)v, kCFNumberLongLongType, &n) && n >= 0) {
            return (uint32_t)n;
        }
    }
    return 0u;
}

static void dev_str_prop(IOHIDDeviceRef dev, CFStringRef key, char *buf, size_t cap)
{
    buf[0] = '\0';
    CFTypeRef v = IOHIDDeviceGetProperty(dev, key);
    if (v && CFGetTypeID(v) == CFStringGetTypeID()) {
        (void)CFStringGetCString((CFStringRef)v, buf, (CFIndex)cap, kCFStringEncodingUTF8);
    }
}

static void hid_input_value_cb(void *ctx, IOReturn result, void *sender, IOHIDValueRef value)
{
    (void)ctx;
    (void)sender;
    if (!g_running || result != kIOReturnSuccess || !value) {
        return;
    }
    IOHIDElementRef elem = IOHIDValueGetElement(value);
    if (!elem) {
        return;
    }
    IOHIDDeviceRef dev = IOHIDElementGetDevice(elem);
    if (!dev) {
        return;
    }
    const CFIndex int_val = IOHIDValueGetIntegerValue(value);
    if (int_val <= 0) {
        return;
    }

    const uint32_t vid = dev_u32_prop(dev, CFSTR(kIOHIDVendorIDKey));
    const uint32_t pid = dev_u32_prop(dev, CFSTR(kIOHIDProductIDKey));
    const uint32_t dev_page = dev_u32_prop(dev, CFSTR(kIOHIDPrimaryUsagePageKey));
    const uint32_t dev_usage = dev_u32_prop(dev, CFSTR(kIOHIDPrimaryUsageKey));
    char product[128];
    char transport[64];
    dev_str_prop(dev, CFSTR(kIOHIDProductKey), product, sizeof(product));
    dev_str_prop(dev, CFSTR(kIOHIDTransportKey), transport, sizeof(transport));

    const uint32_t elem_page = IOHIDElementGetUsagePage(elem);
    const uint32_t elem_usage = IOHIDElementGetUsage(elem);

    if (liuqin_osk_is_touch_or_stylus(vid, pid, dev_page, dev_usage, product)) {
        /* Touch button press or stylus tip/in-range contact. */
        if ((elem_page == kHIDPage_Button && elem_usage == 1u) ||
            (elem_page == kHIDPage_Digitizer && (elem_usage == kHIDUsage_Dig_TipSwitch ||
                                                 elem_usage == kHIDUsage_Dig_InRange))) {
            LiuqinOskEvent evt;
            memset(&evt, 0, sizeof(evt));
            evt.type = LIUQIN_OSK_EVT_TOUCH_INPUT;
            evt.now_ms = monotonic_ms();
            dispatch_policy_event(&evt, "hid-touch");
        }
        return;
    }

    /* Hardware key press from either Xiaomi cover or an external physical keyboard. */
    if (elem_page == kHIDPage_KeyboardOrKeypad && elem_usage >= 0x04u && elem_usage <= 0xe7u) {
        const bool is_cover = (vid == LIUQIN_OSK_VENDOR_ID && pid == LIUQIN_OSK_COVER_PRODUCT_ID);
        const bool is_ext = liuqin_osk_is_external_keyboard(
            vid, pid, dev_page, dev_usage, "", transport, product);
        if (is_cover || is_ext) {
            LiuqinOskEvent evt;
            memset(&evt, 0, sizeof(evt));
            evt.type = LIUQIN_OSK_EVT_HW_KEY_PRESS;
            evt.now_ms = monotonic_ms();
            dispatch_policy_event(&evt, is_cover ? "cover-key" : "external-key");
        }
    }
}

static void ua_changed_cb(CFNotificationCenterRef center, void *observer,
                          CFNotificationName name, const void *obj, CFDictionaryRef info)
{
    (void)center;
    (void)observer;
    (void)name;
    (void)obj;
    (void)info;
    if (!g_running || g_applying_ua || !g_ua.ready) {
        return;
    }
    const bool now_sc = g_ua.switch_control_enabled ? (g_ua.switch_control_enabled() != false) : false;
    if (now_sc != g_policy.switch_control_active) {
        LiuqinOskEvent sc_evt;
        memset(&sc_evt, 0, sizeof(sc_evt));
        sc_evt.type = LIUQIN_OSK_EVT_SWITCH_CONTROL;
        sc_evt.now_ms = monotonic_ms();
        sc_evt.switch_control_active = now_sc;
        dispatch_policy_event(&sc_evt, "ua-switch-control");
    }

    const bool now_enabled = g_ua.is_enabled() != false;
    if (now_enabled != g_policy.osk_visible) {
        LiuqinOskEvent evt;
        memset(&evt, 0, sizeof(evt));
        evt.type = now_enabled ? LIUQIN_OSK_EVT_USER_SHOW : LIUQIN_OSK_EVT_USER_DISMISS;
        evt.now_ms = monotonic_ms();
        note("observed user OSK toggle -> %s", now_enabled ? "shown" : "dismissed");
        dispatch_policy_event(&evt, "ua-notification");
    }
}

static void scan_snapshot(bool verbose_probe)
{
    g_cover_attached = false;
    g_external_count = 0u;
    bool cover_found = false;

    io_iterator_t cit = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching(LIUQIN_OSK_COVER_CLASS), &cit) ==
        KERN_SUCCESS) {
        for (io_service_t s; (s = IOIteratorNext(cit)) != 0;) {
            uint32_t pid = 0u;
            if (read_u32_prop(s, CFSTR(kIOHIDProductIDKey), &pid) && pid == LIUQIN_OSK_COVER_PRODUCT_ID) {
                cover_found = true;
                (void)read_cover_attached(s, &g_cover_attached);
            }
            IOObjectRelease(s);
        }
        IOObjectRelease(cit);
    }

    io_iterator_t it = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOHIDDevice"), &it) == KERN_SUCCESS) {
        for (io_service_t s; (s = IOIteratorNext(it)) != 0;) {
            HidDeviceMeta meta;
            bool is_ext = false;
            inspect_hid_service(s, &meta, &is_ext);
            IOObjectRelease(s);
            if (is_ext) {
                (void)add_external_kbd(&meta);
            }
        }
        IOObjectRelease(it);
    }

    if (verbose_probe) {
        const bool enabled = g_ua.ready ? (g_ua.is_enabled() != false) : false;
        const bool sc = (g_ua.ready && g_ua.switch_control_enabled)
                            ? (g_ua.switch_control_enabled() != false)
                            : false;
        printf("liuqin-osk-daemon --probe\n");
        printf("  session: %s\n", session_name());
        printf("  backend: %s\n", g_ua.ready ? g_ua.library : g_ua.error);
        printf("  osk: enabled=%d switch-control=%d\n", enabled ? 1 : 0, sc ? 1 : 0);
        printf("  cover: %s attached=%d\n", cover_found ? "found" : "absent", g_cover_attached ? 1 : 0);
        printf("  external-keyboards: %u\n", g_external_count);
    }
}

int main(int argc, char **argv)
{
    bool do_probe = false;
    bool do_once = false;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--probe") == 0) {
            do_probe = true;
        } else if (strcmp(argv[i], "--once") == 0) {
            do_once = true;
        } else if (strcmp(argv[i], "--stderr") == 0) {
            g_stderr = true;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            fprintf(stdout, "usage: liuqin-osk-daemon [--probe | --once] [--stderr]\n");
            return 0;
        } else {
            fprintf(stderr, "usage: liuqin-osk-daemon [--probe | --once] [--stderr]\n");
            return 2;
        }
    }

    g_log = os_log_create(LIUQIN_OSK_APP_ID, "daemon");
    (void)load_ua_backend();

    if (do_probe) {
        scan_snapshot(true);
        return g_ua.ready ? 0 : 1;
    }

    if (!g_ua.ready) {
        note("%s; exiting cleanly", g_ua.error);
        return do_once ? 1 : 0;
    }

    liuqin_osk_init(&g_policy, NULL);

    if (do_once) {
        scan_snapshot(false);
        LiuqinOskEvent once_evt;
        memset(&once_evt, 0, sizeof(once_evt));
        once_evt.type = LIUQIN_OSK_EVT_INIT;
        once_evt.now_ms = monotonic_ms();
        once_evt.cover_attached = g_cover_attached;
        once_evt.external_kbd_count = g_external_count;
        once_evt.osk_visible = g_ua.is_enabled() != false;
        once_evt.switch_control_active =
            g_ua.switch_control_enabled ? (g_ua.switch_control_enabled() != false) : false;
        dispatch_policy_event(&once_evt, "once");
        return 0;
    }

    g_notify_port = IONotificationPortCreate(kIOMainPortDefault);
    if (!g_notify_port) {
        note("IONotificationPortCreate failed");
        return 1;
    }
    CFRunLoopAddSource(CFRunLoopGetMain(), IONotificationPortGetRunLoopSource(g_notify_port),
                       kCFRunLoopCommonModes);

    /* Arm termination before first-match so a removal during startup cannot be missed. */
    if (IOServiceAddMatchingNotification(g_notify_port, kIOTerminatedNotification,
                                         IOServiceMatching("IOHIDDevice"),
                                         hid_terminated_cb, NULL, &g_hid_term_iter) == KERN_SUCCESS) {
        for (io_service_t s; (s = IOIteratorNext(g_hid_term_iter)) != 0;) {
            IOObjectRelease(s);
        }
    }
    if (IOServiceAddMatchingNotification(g_notify_port, kIOFirstMatchNotification,
                                         IOServiceMatching(LIUQIN_OSK_COVER_CLASS),
                                         cover_matched_cb, NULL, &g_cover_match_iter) == KERN_SUCCESS) {
        drain_cover_iterator(g_cover_match_iter);
    }
    if (IOServiceAddMatchingNotification(g_notify_port, kIOFirstMatchNotification,
                                         IOServiceMatching("IOHIDDevice"),
                                         hid_matched_cb, NULL, &g_hid_match_iter) == KERN_SUCCESS) {
        drain_hid_matched(g_hid_match_iter);
    }

    g_hid_mgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    if (g_hid_mgr) {
        IOHIDManagerSetDeviceMatching(g_hid_mgr, NULL);
        IOHIDManagerRegisterInputValueCallback(g_hid_mgr, hid_input_value_cb, NULL);
        IOHIDManagerScheduleWithRunLoop(g_hid_mgr, CFRunLoopGetMain(), kCFRunLoopCommonModes);
        const IOReturn hid_rc = IOHIDManagerOpen(g_hid_mgr, kIOHIDOptionsTypeNone);
        if (hid_rc != kIOReturnSuccess) {
            note("IOHIDManagerOpen returned 0x%x (touch/key fast-path limited until Input Monitoring granted)",
                 (unsigned)hid_rc);
        }
    }

    CFNotificationCenterAddObserver(CFNotificationCenterGetDistributedCenter(), NULL,
                                    ua_changed_cb, LIUQIN_OSK_UA_CHANGED, NULL,
                                    CFNotificationSuspensionBehaviorDeliverImmediately);

    LiuqinOskEvent init_evt;
    memset(&init_evt, 0, sizeof(init_evt));
    init_evt.type = LIUQIN_OSK_EVT_INIT;
    init_evt.now_ms = monotonic_ms();
    init_evt.cover_attached = g_cover_attached;
    init_evt.external_kbd_count = g_external_count;
    init_evt.osk_visible = g_ua.is_enabled() != false;
    init_evt.switch_control_active =
        g_ua.switch_control_enabled ? (g_ua.switch_control_enabled() != false) : false;

    g_running = true;
    note("started (session=%s cover=%d ext=%u)",
         session_name(), g_cover_attached ? 1 : 0, g_external_count);
    dispatch_policy_event(&init_evt, "startup");
    CFRunLoopRun();
    return 0;
}

#else /* Non-Apple host build: portable policy simulator & self-test CLI. */

static const char *host_action_name(LiuqinOskAction act)
{
    switch (act) {
    case LIUQIN_OSK_ACTION_SHOW: return "SHOW";
    case LIUQIN_OSK_ACTION_HIDE: return "HIDE";
    case LIUQIN_OSK_ACTION_NONE:
    default: return "NONE";
    }
}

static int run_host_selftest(void)
{
    LiuqinOskPolicy pol;
    liuqin_osk_init(&pol, NULL);

    LiuqinOskEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = LIUQIN_OSK_EVT_INIT;
    ev.now_ms = 0u;
    ev.cover_attached = true;
    ev.osk_visible = true;
    LiuqinOskDecision d = liuqin_osk_step(&pol, &ev);
    if (d.action != LIUQIN_OSK_ACTION_HIDE) {
        fprintf(stderr, "selftest fail: expected HIDE on startup with cover attached\n");
        return 1;
    }

    /* Detach -> settle -> touch => SHOW. */
    memset(&ev, 0, sizeof(ev));
    ev.type = LIUQIN_OSK_EVT_COVER_DETACHED;
    ev.now_ms = 1000u;
    d = liuqin_osk_step(&pol, &ev);
    if (d.action != LIUQIN_OSK_ACTION_NONE || d.next_timer_ms != LIUQIN_OSK_DEFAULT_DETACH_DEBOUNCE_MS) {
        fprintf(stderr, "selftest fail: expected detach debounce\n");
        return 1;
    }

    ev.type = LIUQIN_OSK_EVT_TOUCH_INPUT;
    ev.now_ms = 1200u;
    d = liuqin_osk_step(&pol, &ev);
    if (d.action != LIUQIN_OSK_ACTION_SHOW) {
        fprintf(stderr, "selftest fail: expected SHOW on detached touch\n");
        return 1;
    }

    /* Hardware key => immediate HIDE. */
    ev.type = LIUQIN_OSK_EVT_HW_KEY_PRESS;
    ev.now_ms = 1250u;
    d = liuqin_osk_step(&pol, &ev);
    if (d.action != LIUQIN_OSK_ACTION_HIDE) {
        fprintf(stderr, "selftest fail: expected HIDE on hw key\n");
        return 1;
    }

    printf("PASS: liuqin-osk-daemon host selftest (%s)\n", host_action_name(d.action));
    return 0;
}

static int run_host_simulate(void)
{
    LiuqinOskPolicy pol;
    liuqin_osk_init(&pol, NULL);
    LiuqinOskEvent init_ev;
    memset(&init_ev, 0, sizeof(init_ev));
    init_ev.type = LIUQIN_OSK_EVT_INIT;
    init_ev.cover_attached = true;
    (void)liuqin_osk_step(&pol, &init_ev);

    char line[256];
    while (fgets(line, sizeof(line), stdin) != NULL) {
        char cmd[32] = {0};
        unsigned long long ts = 0u;
        unsigned long arg = 0u;
        const int n = sscanf(line, "%31s %llu %lu", cmd, &ts, &arg);
        if (n < 2) {
            continue;
        }
        LiuqinOskEvent ev;
        memset(&ev, 0, sizeof(ev));
        ev.now_ms = (uint64_t)ts;
        if (strcmp(cmd, "attach") == 0) {
            ev.type = LIUQIN_OSK_EVT_COVER_ATTACHED;
        } else if (strcmp(cmd, "detach") == 0) {
            ev.type = LIUQIN_OSK_EVT_COVER_DETACHED;
        } else if (strcmp(cmd, "touch") == 0) {
            ev.type = LIUQIN_OSK_EVT_TOUCH_INPUT;
        } else if (strcmp(cmd, "key") == 0) {
            ev.type = LIUQIN_OSK_EVT_HW_KEY_PRESS;
        } else if (strcmp(cmd, "ext") == 0) {
            ev.type = LIUQIN_OSK_EVT_EXT_KBD_CHANGED;
            ev.external_kbd_count = (uint32_t)arg;
        } else if (strcmp(cmd, "dismiss") == 0) {
            ev.type = LIUQIN_OSK_EVT_USER_DISMISS;
        } else if (strcmp(cmd, "show") == 0) {
            ev.type = LIUQIN_OSK_EVT_USER_SHOW;
        } else if (strcmp(cmd, "clear") == 0) {
            ev.type = LIUQIN_OSK_EVT_CLEAR_OVERRIDE;
        } else if (strcmp(cmd, "tick") == 0) {
            ev.type = LIUQIN_OSK_EVT_TICK;
        } else {
            continue;
        }
        const LiuqinOskDecision d = liuqin_osk_step(&pol, &ev);
        printf("%llu %s %s (vis=%d cover=%d ov=%d timer=%u)\n",
               ts, host_action_name(d.action), d.reason,
               d.osk_visible ? 1 : 0, d.cover_attached ? 1 : 0,
               (int)d.override_lock, d.next_timer_ms);
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "--selftest") == 0) {
        return run_host_selftest();
    }
    if (argc >= 2 && strcmp(argv[1], "--simulate") == 0) {
        return run_host_simulate();
    }
    fprintf(stdout,
            "liuqin-osk-daemon (non-Apple host build)\n"
            "usage: liuqin-osk-daemon --selftest | --simulate\n");
    return 0;
}

#endif /* __APPLE__ */
