// SPDX-License-Identifier: BSD-2-Clause-Patent
// The sheng keyboard cover as one HID device: keyboard (report 5), consumer keys (report 6), keyboard power (report 7) and the
// touchpad (report 0x19), compiled against the selected IOHIDFamily source interface. KeyboardProbe.cpp creates it when the cover
// attaches, terminates it when the cover detaches and hands it the controller's input reports; only the touchpad report is rewritten
// (Y from the other edge, palms lifted: wn8030_touchpad_report).
//
// One device with a Keyboard, a Touch Pad and Finger collections is what iPadOS's SmartCoverServiceFilter matches (all three usage
// pairs on one service, a transport without "test"): it turns the touchpad's finger collections into pointer, scroll, scale, rotate
// and tap events and reads the surface size from SurfaceDimensions. IOHIDDevice lists Application and Physical collections in the
// usage pairs, so the fingers are Physical collections. The event driver derives SurfaceDimensions from the X and Y physical ranges
// and converts only centimetres (unit 0x11) to millimetres, so the extents are given in centimetres: 9.35 x 5.55 cm.
//
// Keyboard Power (keyboard page 0x66) as a feature and an input element is the event driver's KeyboardEnabled state: the system shows
// the on-screen keyboard while it is 0. The probe sends 0 while the cover is folded behind the tablet or closed over it.
//
// macOS takes the same keyboard and consumer keys, but neither of the other two: Keyboard Power is its power key (held down for as long
// as the cover is open: the display dimmed and slept, and no key did anything), and its HID event driver makes no pointer events from a
// touchpad's finger collections ("createEventForDigitizerCollection generates null event"; only Apple's own trackpads have a driver).
// There the device is a keyboard and a pointer: the touchpad report becomes relative motion, scroll steps and two buttons
// (Wn8030.c wn8030_pointer_report), and the folded cover is silenced by KeyboardProbe.cpp alone.
#include <IOKit/hid/IOHIDDevice.h>
#include "Wn8030.h"
#include "Wn8030Trackpad.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOCommandGate.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>

static_assert(sizeof(IOHIDDevice) == 0xd0, "26C5035r IOHIDDevice instance ABI");

// 1: the touchpad is a pointer and there is no Keyboard Power (macOS).
#if 1 /* macOS: expose the touchpad as a HID pointer. */
#define NATIVE_COVER_POINTER 1
#else
#define NATIVE_COVER_POINTER 0
#endif

namespace {
#define FINGER \
    0x05, 0x0d, 0x09, 0x22, 0xa1, 0x00, \
    0x09, 0x42, 0x09, 0x32, 0x09, 0x47, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x03, 0x81, 0x02, \
    0x95, 0x05, 0x81, 0x03, \
    0x09, 0x51, 0x26, 0xff, 0x00, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02, \
    0x05, 0x01, 0x65, 0x11, 0x55, 0x0e, 0x75, 0x10, \
    0x09, 0x30, 0x26, 0xe7, 0x0b, 0x46, 0xa7, 0x03, 0x81, 0x02, \
    0x09, 0x31, 0x26, 0xef, 0x07, 0x46, 0x2b, 0x02, 0x81, 0x02, \
    0x65, 0x00, 0x55, 0x00, 0x45, 0x00, \
    0xc0,
const uint8_t kTouchDescriptor[] = {
    // NT36532 touchscreen pointer (Report ID 0x1b), landscape logical extent 2880 x 1800.
    0x05,0x01,0x09,0x02,0xa1,0x01,0x85,0x1b,0x09,0x01,0xa1,0x00,
    0x05,0x09,0x19,0x01,0x29,0x01,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x01,0x81,0x02,
    0x75,0x07,0x95,0x01,0x81,0x03,
    0x05,0x01,0x09,0x30,0x15,0x00,0x26,0x3f,0x0b,0x75,0x10,0x95,0x01,0x81,0x02,
    0x09,0x31,0x26,0x07,0x07,0x81,0x02,0xc0,0xc0,
    // Xiaomi Smart Pen 2 Digitizer Pen (Report ID 0x1c): Tip, Barrel, Eraser, InRange,
    // X (0..2879), Y (0..1799), Tip Pressure (0..4095), X/Y Tilt (-60..+60 deg).
    0x05,0x0d,0x09,0x02,0xa1,0x01,0x85,0x1c,0x09,0x20,0xa1,0x00,
    0x09,0x42,0x09,0x44,0x09,0x45,0x09,0x32,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x04,0x81,0x02,
    0x95,0x04,0x81,0x03,
    0x05,0x01,0x09,0x30,0x15,0x00,0x26,0x3f,0x0b,0x75,0x10,0x95,0x01,0x81,0x02,
    0x09,0x31,0x26,0x07,0x07,0x81,0x02,
    0x05,0x0d,0x09,0x30,0x26,0xff,0x0f,0x81,0x02,
    0x09,0x3d,0x09,0x3e,0x15,0xc4,0x25,0x3c,0x75,0x08,0x95,0x02,0x81,0x02,
    0xc0,0xc0,
};
const uint8_t kDescriptor[] = {
    // Keyboard: 8 modifiers, a reserved byte, 6 keys (usages 0 to 0xa4); Caps Lock LED output.
    0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, 0x05,
    0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
    0x95, 0x01, 0x75, 0x08, 0x81, 0x03,
    0x05, 0x08, 0x19, 0x02, 0x29, 0x02, 0x95, 0x01, 0x75, 0x01, 0x91, 0x02,
    0x75, 0x07, 0x91, 0x03,
    0x05, 0x07, 0x19, 0x00, 0x2a, 0xa4, 0x00, 0x15, 0x00, 0x26, 0xa4, 0x00, 0x95, 0x06, 0x75, 0x08, 0x81, 0x00,
#if !NATIVE_COVER_POINTER
    // Keyboard Power: input and feature.
    0x85, 0x07, 0x09, 0x66, 0x15, 0x00, 0x25, 0x01, 0x95, 0x01, 0x75, 0x01, 0x81, 0x02, 0x75, 0x07, 0x81, 0x03,
    0x09, 0x66, 0x75, 0x01, 0xb1, 0x02, 0x75, 0x07, 0xb1, 0x03,
#endif
    0xc0,
    // Consumer keys: one 16-bit usage, 0 to 0x2ff.
    0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01, 0x85, 0x06,
    0x19, 0x00, 0x2a, 0xff, 0x02, 0x15, 0x00, 0x26, 0xff, 0x02, 0x75, 0x10, 0x95, 0x01, 0x81, 0x00,
    0xc0,
#if NATIVE_COVER_POINTER
    // Pointer: two buttons, X and Y as signed 16-bit relative counts, the wheel and the horizontal pan as signed bytes.
    0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x85, 0x1a, 0x09, 0x01, 0xa1, 0x00,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x02, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x02, 0x81, 0x02,
    0x95, 0x06, 0x81, 0x03,
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x16, 0x01, 0x80, 0x26, 0xff, 0x7f, 0x75, 0x10, 0x95, 0x02, 0x81, 0x06,
    0x09, 0x38, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
    0x05, 0x0c, 0x0a, 0x38, 0x02, 0x81, 0x06,
    0xc0, 0xc0,
#else
    // Touchpad: two buttons, three fingers (tip, in range, confidence, contact id, X 0..3047, Y 0..2031), contact count; the contact
    // count maximum as a feature.
    0x05, 0x0d, 0x09, 0x05, 0xa1, 0x01, 0x85, 0x19,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x02, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x02, 0x81, 0x02,
    0x95, 0x06, 0x81, 0x03,
    FINGER FINGER FINGER
    0x05, 0x0d, 0x09, 0x54, 0x15, 0x00, 0x25, 0x03, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
    0x09, 0x55, 0xb1, 0x02,
    0xc0,
#endif
};
#undef FINGER
[[maybe_unused]] constexpr uint8_t kKeyboardId = 0x05, kPowerId = 0x07, kTouchpadId = 0x19, kMaxContacts = 3;
constexpr uint32_t kLongestReport = 21;

void (*volatile gOutputSink)(void *, uint8_t);
void *volatile gOutputContext;

inline uint64_t hidNowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}
}  // namespace

// [0] devices started, [1] input reports, [2] failed input reports, [3] output reports, [4] feature reads, [5] last failure
extern "C" {volatile int32_t native_keyboard_hid_stats[6];}

class ShengKeyboardCover : public IOHIDDevice {
    OSDeclareDefaultStructors(ShengKeyboardCover)
    IOWorkLoop *inputLoop = nullptr;
    IOCommandGate *gate = nullptr;
    volatile uint8_t enabled = 1;
    bool screenOnly = false;
#if NATIVE_COVER_POINTER
    Wn8030Trackpad trackpad = {};
    bool trackpadReady = false;
#endif

    static IOReturn submitAction(OSObject *owner, void *bytes, void *length, void *, void *) {
        ShengKeyboardCover *self = OSDynamicCast(ShengKeyboardCover, owner);
        if (!self) return kIOReturnBadArgument;
        IOBufferMemoryDescriptor *report = IOBufferMemoryDescriptor::withBytes(bytes, reinterpret_cast<uintptr_t>(length), kIODirectionNone);
        const IOReturn result = report ? self->handleReport(report, kIOHIDReportTypeInput, 0) : kIOReturnNoMemory;
        OSSafeReleaseNULL(report);
        if (result) {native_keyboard_hid_stats[2] = native_keyboard_hid_stats[2] + 1; native_keyboard_hid_stats[5] = result;}
        else native_keyboard_hid_stats[1] = native_keyboard_hid_stats[1] + 1;
        return result;
    }

    void dispatchReport(const uint8_t *bytes, uint32_t length) {
        uint8_t copy[kLongestReport];
        memcpy(copy, bytes, length);
        gate->runAction(&ShengKeyboardCover::submitAction, copy, reinterpret_cast<void *>(uintptr_t(length)));
    }

public:
    void configureScreen() {screenOnly=true;}
    using IOHIDDevice::getReport;
    using IOHIDDevice::setReport;
    void submit(const uint8_t *bytes, uint32_t length) {
        if (!gate || !bytes || !length || length > kLongestReport) return;
#if NATIVE_COVER_POINTER
        // Called from the probe's thread only, which owns the trackpad state machine.
        if (!screenOnly) {
            const uint64_t nowMs = hidNowMs();
            if (!trackpadReady) {
                wn8030_tp_init(&trackpad, nullptr);
                trackpadReady = true;
            }
            if (bytes[0] == kKeyboardId && length >= WN8030_TP_KEYBOARD_BYTES) {
                wn8030_tp_notify_key_report(&trackpad, bytes, nowMs);
            } else if (bytes[0] == kTouchpadId) {
                if (length != WN8030_TOUCHPAD_REPORT) return;
                Wn8030GestureOutput out;
                if (!wn8030_tp_process_report(&trackpad, bytes, nowMs, &out)) return;
                uint8_t ptr[WN8030_TP_POINTER_BYTES];
                if (wn8030_tp_encode_pointer_report(&out, ptr)) {
                    dispatchReport(ptr, sizeof ptr);
                }
                uint8_t press[WN8030_TP_POINTER_BYTES], rel[WN8030_TP_POINTER_BYTES];
                if (wn8030_tp_encode_tap_reports(&out, press, rel)) {
                    dispatchReport(press, sizeof press);
                    dispatchReport(rel, sizeof rel);
                }
                uint8_t kpress[WN8030_TP_KEYBOARD_BYTES], krel[WN8030_TP_KEYBOARD_BYTES];
                if (wn8030_tp_encode_shortcut_reports(&out, kpress, krel)) {
                    dispatchReport(kpress, sizeof kpress);
                    dispatchReport(krel, sizeof krel);
                }
                return;
            }
        }
#endif
        dispatchReport(bytes, length);
    }
    void setEnabled(bool on) {
        enabled = on ? 1 : 0;
#if NATIVE_COVER_POINTER
        if (!on && trackpadReady) {
            wn8030_tp_reset(&trackpad);
        }
#else
        const uint8_t report[2] = {kPowerId, enabled};
        submit(report, sizeof report);
#endif
    }

    IOWorkLoop *getWorkLoop() const override {return inputLoop;}
    OSString *newTransportString() const override {return OSString::withCString("I2C");}
    OSString *newProductString() const override {return OSString::withCString(screenOnly?"Xiaomi Pad 6 Pro Touch":"Xiaomi Keyboard");}
    OSNumber *newVendorIDNumber() const override {return OSNumber::withNumber(0x15d9, 32);}
    OSNumber *newProductIDNumber() const override {return OSNumber::withNumber(screenOnly?0x00a4:0x00a3, 32);}
    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        if (!out) return kIOReturnBadArgument;
        *out = IOBufferMemoryDescriptor::withBytes(screenOnly?kTouchDescriptor:kDescriptor,
            screenOnly?sizeof kTouchDescriptor:sizeof kDescriptor, kIODirectionNone);
        return *out ? kIOReturnSuccess : kIOReturnNoMemory;
    }
    // Feature reads: the keyboard power state and the contact count maximum.
    IOReturn getReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) override {
        if (!report || type != kIOHIDReportTypeFeature) return kIOReturnUnsupported;
        const uint8_t id = static_cast<uint8_t>(options & 0xff);
        uint8_t bytes[2] = {id, 0};
#if NATIVE_COVER_POINTER
        return kIOReturnUnsupported;   // this descriptor has no feature report
#else
        if (id == kPowerId) bytes[1] = enabled;
        else if (id == kTouchpadId) bytes[1] = kMaxContacts;
        else return kIOReturnUnsupported;
#endif
        native_keyboard_hid_stats[4] = native_keyboard_hid_stats[4] + 1;
        return report->writeBytes(0, bytes, sizeof bytes) == sizeof bytes ? kIOReturnSuccess : kIOReturnNoSpace;
    }
    // Output: the Caps Lock LED, passed to the probe's thread (the controller is only spoken to from there).
    IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) override {
        if (!report || type != kIOHIDReportTypeOutput) return kIOReturnUnsupported;
        uint8_t bytes[2] = {0, 0};
        const IOByteCount length = report->readBytes(0, bytes, sizeof bytes);
        // With report IDs the report starts with its ID; a report without one is the LED byte alone.
        uint8_t leds;
        if (length >= 2 && bytes[0] == kKeyboardId) leds = bytes[1];
        else if (length == 1 && (options & 0xff) == kKeyboardId) leds = bytes[0];
        else return kIOReturnUnsupported;
        native_keyboard_hid_stats[3] = native_keyboard_hid_stats[3] + 1;
        void (*sink)(void *, uint8_t) = __atomic_load_n(&gOutputSink, __ATOMIC_ACQUIRE);
        if (sink) sink(gOutputContext, leds & 1);
        return kIOReturnSuccess;
    }
    bool start(IOService *provider) override {
        inputLoop = IOWorkLoop::workLoop();
        if (!inputLoop) return false;
        gate = IOCommandGate::commandGate(this);
        if (!gate || inputLoop->addEventSource(gate) != kIOReturnSuccess) {OSSafeReleaseNULL(gate); return false;}
        // The generic HID event personality, as for any keyboard; not built in.
        if (!setProperty("HIDDefaultBehavior", true)) return false;
        if (!IOHIDDevice::start(provider)) {inputLoop->removeEventSource(gate); OSSafeReleaseNULL(gate); return false;}
        native_keyboard_hid_stats[0] = native_keyboard_hid_stats[0] + 1;
        return true;
    }
    void stop(IOService *provider) override {
        if (gate) {inputLoop->removeEventSource(gate); OSSafeReleaseNULL(gate);}
        IOHIDDevice::stop(provider);
    }
    void free() override {
        OSSafeReleaseNULL(gate);
        OSSafeReleaseNULL(inputLoop);
        IOHIDDevice::free();
    }
};
OSDefineMetaClassAndStructors(ShengKeyboardCover, IOHIDDevice)

extern "C" IOService *sheng_keyboard_cover_allocate(void) {return new ShengKeyboardCover;}
extern "C" void sheng_keyboard_cover_input(IOService *device, const uint8_t *report, uint32_t length) {
    ShengKeyboardCover *cover = OSDynamicCast(ShengKeyboardCover, device);
    if (cover) cover->submit(report, length);
}
extern "C" void sheng_keyboard_cover_enable(IOService *device, bool enabled) {
    ShengKeyboardCover *cover = OSDynamicCast(ShengKeyboardCover, device);
    if (cover) cover->setEnabled(enabled);
}
extern "C" void sheng_keyboard_cover_output_sink(void (*sink)(void *, uint8_t), void *context) {
    gOutputContext = context;
    __atomic_store_n(&gOutputSink, sink, __ATOMIC_RELEASE);
}

extern "C" IOService *liuqin_touch_hid_allocate(void) {
    auto device=new ShengKeyboardCover;
    if(device)device->configureScreen();
    return device;
}
