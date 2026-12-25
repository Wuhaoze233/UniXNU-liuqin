#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Fetch pinned xnu-12377.121.6 source and apply or verify kernel/patches/xnu-12377.121.6/series."""
from __future__ import annotations

import argparse
from pathlib import Path
import shutil
import subprocess
import sys
import tomllib

ROOT = Path(__file__).resolve().parents[2]
KERNEL_LOCK = ROOT / 'pins/kernel.lock.toml'
PATCH_ROOT = ROOT / 'kernel/patches/xnu-12377.121.6'
SERIES_FILE = PATCH_ROOT / 'series'


def read_series(series_path: Path = SERIES_FILE) -> list[Path]:
    patches: list[Path] = []
    for raw in series_path.read_text(encoding='utf-8').splitlines():
        line = raw.strip()
        if not line or line.startswith('#'):
            continue
        p = (series_path.parent / line).resolve()
        if not p.is_file():
            raise FileNotFoundError(f'Missing patch listed in {series_path}: {line}')
        patches.append(p)
    return patches


def fetch_xnu(dest: Path) -> Path:
    lock = tomllib.loads(KERNEL_LOCK.read_text(encoding='utf-8'))['xnu']
    url = lock['url']
    commit = lock['commit']
    if (dest / '.git').is_dir():
        head = subprocess.check_output(['git', '-C', str(dest), 'rev-parse', 'HEAD'], text=True).strip()
        if head == commit:
            subprocess.run(['git', '-C', str(dest), 'reset', '--hard', commit], check=True)
            subprocess.run(['git', '-C', str(dest), 'clean', '-fdx'], check=True)
            return dest
        shutil.rmtree(dest)
    dest.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(['git', 'init', '-q', str(dest)], check=True)
    subprocess.run(['git', '-C', str(dest), 'remote', 'add', 'origin', url], check=True)
    subprocess.run(['git', '-C', str(dest), 'fetch', '--depth', '1', 'origin', commit], check=True)
    subprocess.run(['git', '-C', str(dest), 'checkout', '-q', 'FETCH_HEAD'], check=True)
    return dest


def apply_series(xnu_dir: Path, verbose: bool = False) -> tuple[int, list[str]]:
    patches = read_series()
    failures: list[str] = []
    applied = 0
    for idx, patch in enumerate(patches, start=1):
        rel = patch.relative_to(PATCH_ROOT)
        # Use GNU patch (--batch --forward -p1) matching UniXNU's prepare-xnu-source.py
        # (some upstream XNU patches rely on minor line-offset fuzz when stacked across layers).
        proc = subprocess.run(
            ['patch', '-p1', '--batch', '--forward', '--no-backup-if-mismatch', '-i', str(patch)],
            cwd=xnu_dir,
            capture_output=True,
            text=True,
        )
        if proc.returncode != 0:
            failures.append(f'[{idx}/{len(patches)}] {rel}:\n{proc.stdout}\n{proc.stderr}')
            break
        applied += 1
        if verbose:
            print(f'  OK [{idx:02d}/{len(patches)}] {rel}')
    return applied, failures


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--xnu-dir', type=Path, default=Path('/tmp/liuqin-xnu-verify'),
                    help='Directory to fetch/prepare pinned XNU tree')
    ap.add_argument('--no-fetch', action='store_true', help='Assume --xnu-dir is already checked out at pinned commit')
    ap.add_argument('--verbose', action='store_true', help='Print every applied patch')
    args = ap.parse_args(argv)

    if not args.no_fetch:
        print(f'Fetching pinned XNU into {args.xnu_dir} ...')
        fetch_xnu(args.xnu_dir)
    else:
        subprocess.run(['git', '-C', str(args.xnu_dir), 'reset', '--hard', 'HEAD'], check=True)
        subprocess.run(['git', '-C', str(args.xnu_dir), 'clean', '-fdx'], check=True)

    total = len(read_series())
    applied, failures = apply_series(args.xnu_dir, verbose=args.verbose)
    if failures:
        print(f'FAIL: applied {applied}/{total} patches before error:', file=sys.stderr)
        for msg in failures:
            print(msg, file=sys.stderr)
        return 1
    print(f'PASS: all {applied}/{total} XNU 12377.121.6 patches applied cleanly')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
