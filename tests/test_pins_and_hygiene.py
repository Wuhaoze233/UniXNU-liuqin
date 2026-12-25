#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Validate pins/*.lock.toml, Dockerfile tag binding, and zero hardcoded legacy author paths."""
from __future__ import annotations

import hashlib
from pathlib import Path
import re
import subprocess
import sys
import tomllib

ROOT = Path(__file__).resolve().parents[1]
HEX40 = re.compile(r'^[0-9a-f]{40}$')
HEX64 = re.compile(r'^[0-9a-f]{64}$')

FORBIDDEN_PATHS = (
    '/home/kurumin',
    '/media/disk_4',
    '/opt/unixnu-linux',
    '/tmp/linux-liuqin-check',
)
SCAN_SUFFIXES = {'.py', '.sh', '.c', '.cpp', '.h', '.hpp', '.mm', '.toml', '.json', '.yml', '.yaml', '.dts', '.dtsi', '.dsc', '.fdf', '.inf'}


def check_commit(where: str, value: str, errors: list[str]) -> None:
    if not HEX40.match(value):
        errors.append(f'{where}: commit must be 40-char lowercase hex, got {value!r}')


def main() -> int:
    errors: list[str] = []

    # 1. Validate all lockfiles parse cleanly and pin full commit SHAs
    lockfiles = sorted((ROOT / 'pins').glob('*.lock.toml'))
    if len(lockfiles) < 5:
        errors.append(f'Expected at least 5 lockfiles in pins/, found {len(lockfiles)}')

    parsed: dict[str, dict] = {}
    for lf in lockfiles:
        try:
            parsed[lf.name] = tomllib.loads(lf.read_text(encoding='utf-8'))
        except Exception as exc:
            errors.append(f'{lf.name}: TOML parse error: {exc}')

    if 'kernel.lock.toml' in parsed:
        check_commit('kernel.lock.toml:xnu.commit', parsed['kernel.lock.toml']['xnu']['commit'], errors)

    if 'firmware.lock.toml' in parsed:
        for i, tree in enumerate(parsed['firmware.lock.toml'].get('tree', [])):
            check_commit(f'firmware.lock.toml:tree[{i}].commit', tree['commit'], errors)
        if 'ext4' in parsed['firmware.lock.toml']:
            check_commit('firmware.lock.toml:ext4.commit', parsed['firmware.lock.toml']['ext4']['commit'], errors)

    if 'drivers.lock.toml' in parsed:
        for group in ('drivers', 'kits', 'reference'):
            for name, entry in parsed['drivers.lock.toml'].get(group, {}).items():
                check_commit(f'drivers.lock.toml:{group}.{name}.commit', entry['commit'], errors)
                if 'patch' in entry and not (ROOT / entry['patch']).is_file():
                    errors.append(f'drivers.lock.toml:{group}.{name}.patch missing: {entry["patch"]}')

    if 'apple.lock.toml' in parsed:
        for name, entry in parsed['apple.lock.toml'].get('apple_oss_headers', {}).items():
            check_commit(f'apple.lock.toml:apple_oss_headers.{name}.commit', entry['commit'], errors)
        kc_sha = parsed['apple.lock.toml']['source']['26C5035r']['kernelcache_decompressed_sha256']
        if not HEX64.match(kc_sha):
            errors.append(f'apple.lock.toml: invalid kernelcache_decompressed_sha256 {kc_sha!r}')

    # 2. Verify Dockerfile SHA-256 matches pins/kernel-build.lock.toml
    if 'kernel-build.lock.toml' in parsed:
        c = parsed['kernel-build.lock.toml']['container']
        df = ROOT / c['dockerfile']
        if not df.is_file():
            errors.append(f'Missing Dockerfile: {c["dockerfile"]}')
        else:
            actual_sha = hashlib.sha256(df.read_bytes()).hexdigest()
            if c.get('dockerfile_sha256') != actual_sha:
                errors.append(
                    f'pins/kernel-build.lock.toml dockerfile_sha256={c.get("dockerfile_sha256")} != actual {actual_sha}'
                )
            tag_suffix = c['image'].split(':', 1)[-1]
            if tag_suffix != actual_sha[:16]:
                errors.append(
                    f'pins/kernel-build.lock.toml container image tag {tag_suffix!r} != Dockerfile SHA prefix {actual_sha[:16]!r}'
                )

    # 3. Verify zero hardcoded legacy paths across repository code/configs
    # Exclude this test file itself (which defines FORBIDDEN_PATHS).
    self_rel = Path(__file__).resolve().relative_to(ROOT)
    for path in sorted(ROOT.rglob('*')):
        if not path.is_file() or '.git' in path.parts or path.suffix not in SCAN_SUFFIXES:
            continue
        rel = path.relative_to(ROOT)
        if rel == self_rel or rel.parts[0] == 'out':
            continue
        try:
            text = path.read_text(encoding='utf-8')
        except UnicodeDecodeError:
            continue
        for forbidden in FORBIDDEN_PATHS:
            if forbidden in text:
                errors.append(f'{rel}: contains forbidden hardcoded legacy path {forbidden!r}')

    if errors:
        for err in errors:
            print(f'FAIL: {err}', file=sys.stderr)
        return 1
    print(f'PASS: {len(lockfiles)} lockfiles valid, Dockerfile SHA pinned, zero hardcoded legacy paths')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
