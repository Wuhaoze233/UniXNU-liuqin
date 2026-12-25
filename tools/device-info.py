#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Cross-platform (Linux & Windows) Xiaomi Pad 6 Pro (liuqin) hardware inspector & backup guide.

Designed for pre-unlock (ADB read-only) and post-unlock (Fastboot read-only) hardware profiling
so cloud builds match the exact RAM/UFS SKU (e.g. 12+512 GB) and panel vendor (CSOT vs Tianma).
Never writes to or modifies any partition on the tablet.
"""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys


def run_tool(cmd: list[str]) -> tuple[int, str, str]:
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=20)
        return proc.returncode, proc.stdout.strip(), proc.stderr.strip()
    except FileNotFoundError:
        return 127, '', f'{cmd[0]} not found in PATH'
    except subprocess.TimeoutExpired:
        return 124, '', f'timeout running {" ".join(cmd)}'


def detect_panel_from_text(text: str) -> str:
    if 'm81_42_02_0b' in text or 'csot' in text.lower() or '5973' in text:
        return 'CSOT (m81_42_02_0b / pid=0x5973 -> touch-fw=0)'
    if 'm81_36_02_0a' in text or 'tianma' in text.lower() or '5974' in text:
        return 'Tianma (m81_36_02_0a / pid=0x5974 -> touch-fw=1)'
    return 'Unknown (will confirm via /proc/cmdline or dmesg once unlocked)'


def cmd_pre_unlock(args: argparse.Namespace) -> int:
    adb = shutil.which('adb')
    if not adb:
        print('ERROR: adb not found in PATH. Install Android platform-tools first.', file=sys.stderr)
        return 1

    base = [adb] + (['-s', args.serial] if args.serial else [])
    rc, state, err = run_tool(base + ['get-state'])
    if rc != 0 or state != 'device':
        print(f'ERROR: No ADB device ready (state={state!r}, err={err!r}). Enable USB debugging on HyperOS.', file=sys.stderr)
        return 1

    props = [
        'ro.product.device',
        'ro.product.model',
        'ro.product.odm.model',
        'ro.mi.os.version.incremental',
        'ro.build.version.incremental',
        'ro.build.fingerprint',
        'ro.boot.flash.locked',
        'ro.boot.verifiedbootstate',
        'ro.boot.slot_suffix',
        'ro.boot.hardware.sku',
        'ro.boot.dp',
        'vendor.panel.info',
        'sys.panel.info',
    ]
    report: dict[str, str] = {'host_os': platform.platform()}
    for p in props:
        _, out, _ = run_tool(base + ['shell', 'getprop', p])
        if out:
            report[p] = out

    _, meminfo, _ = run_tool(base + ['shell', 'cat /proc/meminfo | head -n 3'])
    m = re.search(r'MemTotal:\s+(\d+)\s+kB', meminfo)
    if m:
        gib = int(m.group(1)) / (1024 * 1024)
        report['ram_detected'] = f'{gib:.2f} GiB (~{12 if gib > 9 else 8} GB SKU)'

    _, df_data, _ = run_tool(base + ['shell', 'df -h /data'])
    if df_data:
        report['data_df'] = df_data.splitlines()[-1]

    _, cmdline, _ = run_tool(base + ['shell', 'cat /proc/cmdline 2>/dev/null || true'])
    _, panel_prop, _ = run_tool(base + ['shell', 'getprop | grep -iE "panel|dsi|lcd|touch" || true'])
    report['panel_vendor_guess'] = detect_panel_from_text(cmdline + '\n' + panel_prop)

    if report.get('ro.product.device') and report['ro.product.device'] != 'liuqin':
        print(f'WARNING: Connected device is {report["ro.product.device"]!r}, NOT "liuqin"!', file=sys.stderr)

    print(json.dumps(report, indent=2, ensure_ascii=False))
    if args.save:
        Path(args.save).write_text(json.dumps(report, indent=2, ensure_ascii=False) + '\n', encoding='utf-8')
        print(f'\nSaved hardware report to {args.save}')
    return 0


def cmd_fastboot_probe(args: argparse.Namespace) -> int:
    fb = shutil.which('fastboot')
    if not fb:
        print('ERROR: fastboot not found in PATH. Install Android platform-tools first.', file=sys.stderr)
        return 1

    base = [fb] + (['-s', args.serial] if args.serial else [])
    rc, out, err = run_tool(base + ['getvar', 'all'])
    raw = '\n'.join(x for x in (out, err) if x)
    if rc != 0 or not raw:
        print(f'ERROR: fastboot getvar all failed (rc={rc}): {err}', file=sys.stderr)
        return 1

    wanted_keys = (
        'product', 'unlocked', 'current-slot', 'socid', 'hw-revision',
        'partition-size:boot_a', 'partition-size:boot_b', 'partition-size:userdata',
        'partition-size:super', 'partition-size:dtbo_a', 'partition-size:vendor_boot_a',
    )
    parsed: dict[str, str] = {}
    for line in raw.splitlines():
        m = re.match(r'^\(bootloader\)\s*([^:]+(?::[^:]+)?):\s*(.*)$', line.strip())
        if m:
            k, v = m.group(1).strip(), m.group(2).strip()
            if k in wanted_keys or k.startswith('slot-'):
                parsed[k] = v

    if 'partition-size:userdata' in parsed:
        try:
            sz = int(parsed['partition-size:userdata'], 16)
            parsed['userdata_gib'] = f'{sz / (1024 ** 3):.2f} GiB'
        except ValueError:
            pass

    print(json.dumps(parsed, indent=2, ensure_ascii=False))
    if parsed.get('product') and parsed['product'] != 'liuqin':
        print(f'WARNING: product={parsed["product"]!r} != liuqin!', file=sys.stderr)
    if parsed.get('unlocked') != 'yes':
        print('NOTE: Bootloader is currently LOCKED (unlocked != yes). Wait until BL unlock completes before fastboot boot.')
    if args.save:
        Path(args.save).write_text(json.dumps(parsed, indent=2, ensure_ascii=False) + '\n', encoding='utf-8')
        print(f'\nSaved fastboot report to {args.save}')
    return 0


def cmd_backup_guide(_args: argparse.Namespace) -> int:
    print(r'''=== Xiaomi Pad 6 Pro (liuqin, 12+512 GB, HyperOS 3) Safe Pre-Flash Checklist ===

1. BEFORE Bootloader Unlock:
   - Back up all personal files/photos off the tablet (BL unlock wipes userdata).
   - Record your exact HyperOS 3 version (Settings -> About tablet) and download the
     matching official Xiaomi Fastboot ROM (.tgz) for liuqin so you have stock images:
     boot.img, init_boot.img, vendor_boot.img, dtbo.img, vbmeta.img.
   - Run read-only ADB profiling while in HyperOS:
       python3 tools/device-info.py pre-unlock --save liuqin-pre-unlock.json

2. IMMEDIATELY AFTER Bootloader Unlock (in Fastboot mode):
   - Verify product=liuqin, socid=531 (0x213), unlocked=yes, active slot, userdata size:
       python3 tools/device-info.py fastboot-probe --save liuqin-fastboot.json
   - Always test our cloud-built images NON-DESTRUCTIVELY in RAM first:
       fastboot boot boot.img
     Never run "fastboot flash boot_a ..." until RAM boot is verified and your stock
     boot_a/boot_b/dtbo/vendor_boot/persist backups are stored safely with SHA-256 hashes!

3. Panel Vendor & Factory Calibration (once temporary Linux/recovery/root shell is available):
   - Read panel string from /proc/cmdline (CSOT m81_42_02_0b vs Tianma m81_36_02_0a).
   - Preserve per-device persist partition (contains Wi-Fi/BT calibration and 4x CS35L41
     factory speaker calibration needed in Phase 2!).
''')
    return 0


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest='cmd', required=True)

    p = sub.add_parser('pre-unlock', help='Read-only ADB hardware & panel profiling on HyperOS 3')
    p.add_argument('-s', '--serial', help='ADB device serial')
    p.add_argument('--save', help='Optional JSON output path')
    p.set_defaults(func=cmd_pre_unlock)

    p = sub.add_parser('fastboot-probe', help='Read-only fastboot getvar profiling')
    p.add_argument('-s', '--serial', help='Fastboot device serial')
    p.add_argument('--save', help='Optional JSON output path')
    p.set_defaults(func=cmd_fastboot_probe)

    p = sub.add_parser('backup-guide', help='Print safe HyperOS 3 BL unlock & backup steps')
    p.set_defaults(func=cmd_backup_guide)

    args = ap.parse_args(argv)
    return args.func(args)


if __name__ == '__main__':
    raise SystemExit(main())
