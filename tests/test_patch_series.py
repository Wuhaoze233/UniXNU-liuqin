#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Static validation of kernel/patches/xnu-12377.121.6/series (completeness, uniqueness, no orphans)."""
from __future__ import annotations

from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]
PATCH_ROOT = ROOT / 'kernel/patches/xnu-12377.121.6'
SERIES = PATCH_ROOT / 'series'


def main() -> int:
    errors: list[str] = []
    listed: list[Path] = []
    seen: set[Path] = set()

    for lineno, raw in enumerate(SERIES.read_text(encoding='utf-8').splitlines(), start=1):
        line = raw.strip()
        if not line or line.startswith('#'):
            continue
        p = (PATCH_ROOT / line).resolve()
        if not p.is_file():
            errors.append(f'series:{lineno}: missing patch {line}')
            continue
        if p in seen:
            errors.append(f'series:{lineno}: duplicate patch {line}')
        seen.add(p)
        listed.append(p)
        txt = p.read_text(encoding='utf-8', errors='replace')
        if '--- ' not in txt or '+++ ' not in txt or '@@ ' not in txt:
            errors.append(f'{line}: missing unified diff headers (--- / +++ / @@)')

    actual = {p.resolve() for p in PATCH_ROOT.rglob('*.patch')}
    orphans = sorted(actual - seen)
    for o in orphans:
        errors.append(f'Orphaned patch not listed in series: {o.relative_to(PATCH_ROOT)}')

    if errors:
        for e in errors:
            print(f'FAIL: {e}', file=sys.stderr)
        return 1
    print(f'PASS: {len(listed)} patches in series verified (0 missing, 0 duplicate, 0 orphaned)')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
