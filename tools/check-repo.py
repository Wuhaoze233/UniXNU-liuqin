#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Unified repository gatekeeper: runs every offline test in tests/host-tests.toml."""
from __future__ import annotations

import argparse
from pathlib import Path
import subprocess
import sys
import tomllib

ROOT = Path(__file__).resolve().parents[1]
REGISTRY = ROOT / 'tests/host-tests.toml'


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--verify-xnu', action='store_true', help='Also fetch pinned xnu-12377.121.6 and verify patch apply')
    ap.add_argument('--xnu-dir', type=Path, default=Path('/tmp/liuqin-xnu-verify'))
    args = ap.parse_args(argv)

    spec = tomllib.loads(REGISTRY.read_text(encoding='utf-8'))
    tests = list(spec.get('test', []))
    if args.verify_xnu:
        tests.append({
            'name': 'xnu-patch-apply',
            'cmd': ['python3', 'tools/build-support/kernel.py', '--xnu-dir', str(args.xnu_dir)],
        })

    failed: list[str] = []
    for t in tests:
        name = t['name']
        cmd = t['cmd']
        print(f'==> [{name}] {" ".join(cmd)}', flush=True)
        res = subprocess.run(cmd, cwd=ROOT)
        if res.returncode != 0:
            failed.append(name)

    print()
    if failed:
        print(f'FAIL: {len(failed)}/{len(tests)} checks failed: {", ".join(failed)}', file=sys.stderr)
        return 1
    print(f'ALL {len(tests)} CHECKS PASSED')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
