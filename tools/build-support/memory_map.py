#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Validate boards/liuqin/memory-map.json and emit liuqinPkg MemoryMapLib.c for 12 GB or 8 GB SKUs."""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[2]
MAP_JSON = ROOT / 'boards/liuqin/memory-map.json'
OUT_C = ROOT / 'boot/uefi/Platforms/Xiaomi/liuqinPkg/Library/MemoryMapLib/MemoryMapLib.c'


def parse_hex(value: str) -> int:
    return int(value, 16) if isinstance(value, str) else int(value)


def validate_variant(data: dict, ram_gb: str) -> list[str]:
    errors: list[str] = []
    variants = data.get('high_dram_variants', {})
    if ram_gb not in variants:
        return [f'Unknown RAM SKU {ram_gb!r}; expected one of {sorted(variants)}']

    groups = [
        ('low_ddr_regions', data['low_ddr_regions']),
        (f'high_dram_variants[{ram_gb}]', variants[ram_gb]['regions']),
        ('other_memory_regions', data['other_memory_regions']),
        ('register_regions', data['register_regions']),
    ]

    all_ranges: list[tuple[int, int, str]] = []
    for group_name, entries in groups:
        for entry in entries:
            name = entry['name']
            addr = parse_hex(entry['address'])
            length = parse_hex(entry['length'])
            if length <= 0:
                errors.append(f'{group_name}/{name}: non-positive length {length:#x}')
            if addr & 0xFFF or length & 0xFFF:
                errors.append(f'{group_name}/{name}: not 4 KiB aligned ({addr:#x} + {length:#x})')
            all_ranges.append((addr, addr + length, f'{group_name}/{name}'))

    all_ranges.sort()
    for (s1, e1, n1), (s2, e2, n2) in zip(all_ranges, all_ranges[1:]):
        if s2 < e1:
            errors.append(f'Overlap: {n1} ({s1:#x}..{e1:#x}) overlaps {n2} ({s2:#x}..{e2:#x})')

    # Verify required critical liuqin physical reservations are present and exact.
    by_name = {e['name']: (parse_hex(e['address']), parse_hex(e['length']), e['type'])
               for _, grp in groups for e in grp}
    required = {
        'UEFI FD': (0xA7100000, 0x00300000),
        'UEFI Stack': (0xA760D000, 0x00040000),
        'Display Reserved': (0xB8000000, 0x02B00000),
        'DRAM High Main': None,
        'HYP Reserved': (0x830000000, 0x10000000),
    }
    for req_name, expected in required.items():
        if req_name not in by_name:
            errors.append(f'Missing required region: {req_name}')
        elif expected is not None and by_name[req_name][:2] != expected:
            errors.append(
                f'Region {req_name} mismatch: got ({by_name[req_name][0]:#x}, {by_name[req_name][1]:#x}), '
                f'expected ({expected[0]:#x}, {expected[1]:#x})'
            )

    # Verify DarwinBoot managed window + outside adoption span constraint (<= 4 GiB span below main).
    owned = parse_hex(variants[ram_gb]['owned_memory_size'])
    main_base, main_len, _ = by_name['DRAM High Main']
    if main_len < owned + 0x10000000:
        errors.append(
            f'DRAM High Main ({main_len:#x}) must exceed owned_memory_size ({owned:#x}) by at least 256 MiB for UEFI headroom'
        )
    outside_span = main_base - 0x800000000
    if outside_span > 0x100000000:
        errors.append(
            f'Outside high-DRAM span ({outside_span:#x}) exceeds 4 GiB DarwinBoot outside-table limit'
        )
    return errors


def format_region_row(entry: dict) -> str:
    name = f'"{entry["name"]}",'
    addr = f'{entry["address"]},'
    length = f'{entry["length"]},'
    hob = f'{entry["hob"]},'
    res = f'{entry["resource"]},'
    attr = f'{entry["attr"]},'
    mtype = f'{entry["type"]},'
    arm = entry['arm']
    return f'  {{{name:<22} {addr:<12} {length:<12} {hob:<10} {res:<13} {attr:<18} {mtype:<11} {arm}}}'


def render_c(data: dict, ram_gb: str) -> str:
    variant = data['high_dram_variants'][ram_gb]
    sections = [
        ('Low DDR Regions (0x80000000 .. 0x100000000)', data['low_ddr_regions']),
        (f'High DRAM Regions ({ram_gb} GB SKU: {variant["comment"]})', variant['regions']),
        ('Other Memory Regions', data['other_memory_regions']),
        ('Register Regions', data['register_regions']),
    ]

    lines = [
        '/** @file',
        f'  Memory map of the Xiaomi Pad 6 Pro (liuqin, Qualcomm SM8475, {ram_gb} GB SKU).',
        '',
        f'  Generated from boards/liuqin/memory-map.json ({data["firmware_reference"]}).',
        '  Do not hand-edit; regenerate with: tools/build memory-map --ram-gb ' + ram_gb,
        '',
        '  SPDX-License-Identifier: BSD-2-Clause-Patent',
        '**/',
        '#include <Library/MemoryMapLib.h>',
        '',
        'STATIC',
        'EFI_MEMORY_REGION_DESCRIPTOR',
        'gMemoryDescriptor[] = {',
        '  // Name,                Address,     Length,      HobOption, ResourceType, ResourceAttribute, MemoryType, ArmAttribute',
    ]

    total = sum(len(entries) for _, entries in sections)
    emitted = 0
    for title, entries in sections:
        lines.append('')
        lines.append(f'  // {title}')
        for entry in entries:
            emitted += 1
            suffix = ',' if emitted < total else ''
            lines.append(format_region_row(entry) + suffix)

    lines.extend([
        '};',
        '',
        'VOID',
        'GetMemoryMap (',
        '  OUT EFI_MEMORY_REGION_DESCRIPTOR **MemoryDescriptor,',
        '  OUT UINT8                         *MemoryDescriptorCount)',
        '{',
        '  *MemoryDescriptor      = gMemoryDescriptor;',
        '  *MemoryDescriptorCount = ARRAY_SIZE (gMemoryDescriptor);',
        '}',
        '',
    ])
    return '\n'.join(lines)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--ram-gb', choices=('12', '8'), default='12', help='Target RAM SKU in GiB (default: 12)')
    ap.add_argument('--output', type=Path, default=OUT_C, help='Output C source path')
    ap.add_argument('--check', action='store_true', help='Verify output matches generated content without writing')
    args = ap.parse_args(argv)

    data = json.loads(MAP_JSON.read_text(encoding='utf-8'))
    for sku in sorted(data['high_dram_variants']):
        errs = validate_variant(data, sku)
        if errs:
            for e in errs:
                print(f'ERROR [RAM {sku} GB]: {e}', file=sys.stderr)
            return 1

    rendered = render_c(data, args.ram_gb)
    if args.check:
        if not args.output.is_file() or args.output.read_text(encoding='utf-8') != rendered:
            print(f'FAIL: {args.output} is out of date for {args.ram_gb} GB SKU; run tools/build memory-map --ram-gb {args.ram_gb}', file=sys.stderr)
            return 1
        print(f'PASS: {args.output.relative_to(ROOT)} matches boards/liuqin/memory-map.json ({args.ram_gb} GB SKU)')
        return 0

    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(rendered, encoding='utf-8')
    print(f'Generated {args.output} ({args.ram_gb} GB SKU)')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
