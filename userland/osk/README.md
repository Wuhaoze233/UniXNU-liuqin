<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Xiaomi Pad 6 Pro (`liuqin`) Automatic On-Screen Keyboard (OSK) Daemon

Event-driven macOS userland LaunchAgent (`com.unixnu.liuqin.osk`) that manages macOS's native Accessibility Keyboard based on the Nanosic WN8030 magnetic keyboard cover, external USB/Bluetooth keyboards, and NT36532 touch / Xiaomi Smart Pen 2 input.

## Files

- `liuqin_osk_policy.h` — Pure C11 / C++17 state machine (zero dynamic allocation, Linux host-testable) implementing attach/detach debounce, touch-to-show triggering, immediate hide on keyboard attach or hardware key press, user override locks, external keyboard filtering, and Switch Control protection.
- `liuqin_osk_daemon.c` — Pure C11 daemon integrating IOKit (`IONotificationPort`, `IOHIDManager`) and `UniversalAccessCore` (`UAVirtualKeyboardIsEnabled` / `UAVirtualKeyboardSetEnabled`) on macOS (`__APPLE__`), with a `--selftest` / `--simulate` host CLI on Linux.
- `com.unixnu.liuqin.osk.plist` — `launchd` LaunchAgent loading in both `LoginWindow` and `Aqua` GUI sessions.

## Policy Summary

1. **Auto-Show**: When the WN8030 magnetic cover is detached (debounced `150 ms` against pogo-pin flex / Hall bounce), no external physical USB/BT keyboard is present, and touch (`0x15d9:0x00a4`) or Xiaomi Smart Pen 2 digitizer input occurs, the daemon enables the macOS Accessibility Keyboard.
2. **Immediate Auto-Hide**: Snapping the magnetic cover on, plugging/pairing an external physical keyboard, or pressing any hardware key immediately hides the Accessibility Keyboard (`0 ms` attach latency by default, plus a `300 ms` post-hide touch cooldown).
3. **User Override Lock**:
   - Closing the OSK manually while detached engages `USER_HIDDEN` so reading, video playback, or drawing with Smart Pen 2 will not pop the keyboard back up on every tap. Re-enabling OSK manually or cycling a physical keyboard restores automatic mode.
   - Enabling the OSK manually while a hardware keyboard is attached engages `USER_SHOWN` so the daemon does not dismiss it until the user closes it.
4. **Switch Control Guard**: Whenever macOS Switch Control is active, the daemon makes no changes.

## Build & Install (on macOS `arm64e`)

```sh
clang -std=c11 -O2 -Wall -Wextra -Werror \
    -framework CoreFoundation -framework IOKit \
    userland/osk/liuqin_osk_daemon.c -o liuqin-osk-daemon

sudo install -m 0755 -d /usr/local/libexec
sudo install -m 0755 liuqin-osk-daemon /usr/local/libexec/liuqin-osk-daemon
sudo install -m 0644 userland/osk/com.unixnu.liuqin.osk.plist /Library/LaunchAgents/com.unixnu.liuqin.osk.plist
launchctl bootstrap gui/$(id -u) /Library/LaunchAgents/com.unixnu.liuqin.osk.plist
```

## Diagnostics

```sh
# Print detected session, UniversalAccessCore backend, cover state, and external keyboards:
/usr/local/libexec/liuqin-osk-daemon --probe

# Run one reconciliation pass with stderr logging:
/usr/local/libexec/liuqin-osk-daemon --once --stderr
```

## Host Verification (Linux)

```sh
python3 tests/input/test_wn8030_trackpad.py
```
