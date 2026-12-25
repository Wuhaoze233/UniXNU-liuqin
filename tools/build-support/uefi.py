#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Fetch pinned Mu-Silicium UEFI trees, apply the liuqinPkg overlay, and build SILICIUM_UEFI.fd."""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tomllib

ROOT = Path(__file__).resolve().parents[2]
FW_LOCK = ROOT / 'pins/firmware.lock.toml'
DRV_LOCK = ROOT / 'pins/drivers.lock.toml'
CLANGPDB_TOOLS = ('clang', 'lld-link', 'llvm-lib', 'llvm-rc')


def clone_pinned(dest: Path, url: str, commit: str) -> None:
    if (dest / '.git').is_dir():
        head = subprocess.check_output(['git', '-C', str(dest), 'rev-parse', 'HEAD'], text=True).strip()
        if head == commit:
            subprocess.run(['git', '-C', str(dest), 'reset', '--hard', commit], check=True)
            subprocess.run(['git', '-C', str(dest), 'clean', '-fd'], check=True)
            return
        shutil.rmtree(dest)
    dest.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(['git', 'init', '-q', str(dest)], check=True)
    subprocess.run(['git', '-C', str(dest), 'remote', 'add', 'origin', url], check=True)
    subprocess.run(['git', '-C', str(dest), 'fetch', '--depth', '1', 'origin', commit], check=True)
    subprocess.run(['git', '-C', str(dest), 'checkout', '-q', 'FETCH_HEAD'], check=True)


def find_llvm_tool(name: str) -> str:
    for candidate in (name, f'{name}-18', f'{name}-19', f'{name}-20', f'{name}-21'):
        found = shutil.which(candidate)
        if found:
            return found
    raise FileNotFoundError(f'Required CLANGPDB tool not found in PATH: {name}')


def prepare_clang_bin(directory: Path) -> str:
    directory.mkdir(parents=True, exist_ok=True)
    for name in CLANGPDB_TOOLS:
        target = find_llvm_tool(name)
        link = directory / name
        if link.is_symlink() or link.exists():
            link.unlink()
        link.symlink_to(target)
    return str(directory) + '/'


def stage_workspace(work_dir: Path, ram_gb: str) -> tuple[Path, Path]:
    fw = tomllib.loads(FW_LOCK.read_text(encoding='utf-8'))
    drvs = tomllib.loads(DRV_LOCK.read_text(encoding='utf-8'))

    uefi_dir = work_dir / 'uefi-sheng'
    for tree in fw['tree']:
        rel = tree['path']
        target = uefi_dir if rel == '.' else uefi_dir / rel
        print(f'Fetching {rel} @ {tree["commit"][:12]} ...', flush=True)
        clone_pinned(target, tree['url'], tree['commit'])

    darwin_dir = work_dir / 'DarwinBoot'
    db = drvs['drivers']['DarwinBoot']
    print(f'Fetching DarwinBoot @ {db["commit"][:12]} ...', flush=True)
    clone_pinned(darwin_dir, db['url'], db['commit'])

    # Install liuqinPkg overlay and generate SKU-specific MemoryMapLib.c
    pkg_dst = uefi_dir / 'Platforms/Xiaomi/liuqinPkg'
    if pkg_dst.exists():
        shutil.rmtree(pkg_dst)
    shutil.copytree(ROOT / 'boot/uefi/Platforms/Xiaomi/liuqinPkg', pkg_dst)

    cfg_dst = uefi_dir / 'Resources/Configs/liuqin.toml'
    cfg_dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(ROOT / 'boot/uefi/Resources/Configs/liuqin.toml', cfg_dst)

    subprocess.run(
        [
            sys.executable,
            str(ROOT / 'tools/build-support/memory_map.py'),
            '--ram-gb', ram_gb,
            '--output', str(pkg_dst / 'Library/MemoryMapLib/MemoryMapLib.c'),
        ],
        check=True,
    )
    return uefi_dir, darwin_dir


def build_uefi(work_dir: Path, ram_gb: str, target: str, out_dir: Path, stage_only: bool) -> Path | None:
    fw = tomllib.loads(FW_LOCK.read_text(encoding='utf-8'))['liuqin']
    uefi_dir, darwin_dir = stage_workspace(work_dir, ram_gb)
    if stage_only:
        print(f'Staged UEFI workspace at {uefi_dir} ({ram_gb} GB SKU)')
        return None

    jobs = str(os.cpu_count() or 4)
    edk2_dir = uefi_dir / 'Mu_Basecore'
    tools_dir = edk2_dir / 'BaseTools'
    if not (tools_dir / 'Source/C/bin/GenFw').is_file():
        print('Building EDK II BaseTools ...', flush=True)
        subprocess.run(['make', '-C', str(tools_dir / 'Source/C'), f'-j{jobs}'], check=True)

    conf_dir = work_dir / 'edk2-conf'
    conf_dir.mkdir(parents=True, exist_ok=True)
    for name in ('target', 'tools_def', 'build_rule'):
        shutil.copy2(tools_dir / 'Conf' / f'{name}.template', conf_dir / f'{name}.txt')

    clang_bin = prepare_clang_bin(work_dir / 'clang-bin')

    pkg_paths = [
        str(uefi_dir),
        str(uefi_dir / 'Platforms/Xiaomi'),
        str(ROOT / 'boot/menu'),
        str(darwin_dir),
        str(edk2_dir),
        str(uefi_dir / 'Common/Mu'),
        str(uefi_dir / 'Common/Mu_OEM_Sample'),
        str(uefi_dir / 'Silicon/Qualcomm'),
        str(uefi_dir / 'Silicon/Silicium'),
        str(uefi_dir / 'Silicium-ACPI'),
        str(uefi_dir / 'Silicium-ACPI/Platforms/Xiaomi'),
        str(uefi_dir / 'Silicium-ACPI/Silicon/Qualcomm'),
    ]

    env = os.environ.copy()
    env['WORKSPACE'] = str(uefi_dir)
    env['EDK_TOOLS_PATH'] = str(tools_dir)
    env['CONF_PATH'] = str(conf_dir)
    env['PACKAGES_PATH'] = ':'.join(pkg_paths)
    env['PYTHON_COMMAND'] = sys.executable
    env['CLANG_BIN'] = clang_bin
    env['PATH'] = os.pathsep.join([
        str(tools_dir / 'BinWrappers/PosixLike'),
        str(tools_dir / 'Source/C/bin'),
        env.get('PATH', ''),
    ])
    env.setdefault(
        'SOURCE_DATE_EPOCH',
        subprocess.check_output(['git', '-C', str(uefi_dir), 'log', '-1', '--format=%ct'], text=True).strip(),
    )

    patch_path = uefi_dir / 'Resources/MuPatches/Gic-Spurious.patch'
    applied_patch = False
    if patch_path.is_file():
        check = subprocess.run(['git', '-C', str(edk2_dir), 'apply', '--check', str(patch_path)], capture_output=True)
        if check.returncode == 0:
            subprocess.run(['git', '-C', str(edk2_dir), 'apply', str(patch_path)], check=True)
            applied_patch = True

    try:
        cmd = [
            'build',
            '-p', 'Platforms/Xiaomi/liuqinPkg/liuqin.dsc',
            '-a', 'AARCH64',
            '-b', target,
            '-t', 'CLANGPDB',
            '-n', jobs,
            '-D', f'FD_BASE={fw["fd_base"]:#x}',
            '-D', f'FD_SIZE={fw["fd_size"]:#x}',
            '-D', f'FD_BLOCKS={fw["fd_size"] // 0x1000}',
            '-D', 'ENABLE_SECUREBOOT=1',
            '-D', 'DEVICE_MODEL=liuqin',
            '-D', 'MEMORY_PROTECTION=TRUE',
            '-D', 'SHIP_MODE=FALSE',
            '-D', f'BUILDID_STRING=liuqin-macos27-{ram_gb}gb',
        ]
        print('+ ' + ' '.join(cmd), flush=True)
        subprocess.run(cmd, cwd=uefi_dir, env=env, check=True)
    finally:
        if applied_patch:
            subprocess.run(['git', '-C', str(edk2_dir), 'apply', '--reverse', str(patch_path)], check=False)

    fd = uefi_dir / f'Build/liuqinPkg/{target}_CLANGPDB/FV/SILICIUM_UEFI.fd'
    if not fd.is_file() or fd.stat().st_size != fw['fd_size']:
        raise FileNotFoundError(f'Expected {fw["fd_size"]:#x}-byte UEFI FD not found: {fd}')
    out_dir.mkdir(parents=True, exist_ok=True)
    out_fd = out_dir / f'SILICIUM_UEFI-liuqin-{ram_gb}gb.fd'
    shutil.copy2(fd, out_fd)
    print(f'Built UEFI FD: {out_fd} ({out_fd.stat().st_size} bytes)')
    return out_fd


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--ram-gb', choices=('12', '8'), default='12')
    ap.add_argument('--target', choices=('DEBUG', 'RELEASE'), default='DEBUG')
    ap.add_argument('--work-dir', type=Path, default=Path('/tmp/liuqin-uefi-work'))
    ap.add_argument('--out-dir', type=Path, default=ROOT / 'out/uefi')
    ap.add_argument('--stage-only', action='store_true')
    args = ap.parse_args(argv)
    build_uefi(args.work_dir, args.ram_gb, args.target, args.out_dir, args.stage_only)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
