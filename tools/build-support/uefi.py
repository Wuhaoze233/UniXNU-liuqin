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


def clone_pinned(dest: Path, url: str, commit: str) -> None:
    if (dest / '.git').is_dir():
        head = subprocess.check_output(['git', '-C', str(dest), 'rev-parse', 'HEAD'], text=True).strip()
        if head == commit:
            subprocess.run(['git', '-C', str(dest), 'reset', '--hard', commit], check=True)
            return
        shutil.rmtree(dest)
    dest.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(['git', 'init', '-q', str(dest)], check=True)
    subprocess.run(['git', '-C', str(dest), 'remote', 'add', 'origin', url], check=True)
    subprocess.run(['git', '-C', str(dest), 'fetch', '--depth', '1', 'origin', commit], check=True)
    subprocess.run(['git', '-C', str(dest), 'checkout', '-q', 'FETCH_HEAD'], check=True)


def stage_workspace(work_dir: Path, ram_gb: str) -> tuple[Path, Path]:
    fw = tomllib.loads(FW_LOCK.read_text(encoding='utf-8'))
    drvs = tomllib.loads(DRV_LOCK.read_text(encoding='utf-8'))

    uefi_dir = work_dir / 'uefi-sheng'
    for tree in fw['tree']:
        rel = tree['path']
        target = uefi_dir if rel == '.' else uefi_dir / rel
        print(f'Fetching {rel} @ {tree["commit"][:12]} ...')
        clone_pinned(target, tree['url'], tree['commit'])

    darwin_dir = work_dir / 'DarwinBoot'
    db = drvs['drivers']['DarwinBoot']
    print(f'Fetching DarwinBoot @ {db["commit"][:12]} ...')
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

    env = os.environ.copy()
    env['LIUQIN_BOOT_MENU_DIR'] = str(ROOT / 'boot/menu')
    env['LIUQIN_DARWINBOOT_DIR'] = str(darwin_dir)
    env['GCC5_AARCH64_PREFIX'] = env.get('GCC5_AARCH64_PREFIX', 'aarch64-linux-gnu-')
    env['CLANGPDB_AARCH64_PREFIX'] = env.get('CLANGPDB_AARCH64_PREFIX', 'aarch64-linux-gnu-')

    # Build BaseTools if needed
    basetools_bin = uefi_dir / 'Mu_Basecore/BaseTools/BinWrappers/PosixLike/GenFv'
    if not basetools_bin.exists():
        subprocess.run(['make', '-C', str(uefi_dir / 'Mu_Basecore/BaseTools'), f'-j{os.cpu_count() or 4}'], check=True, env=env)

    # Invoke EDK2 build directly via edksetup + build (reproducible without external stuart wrappers)
    pkg_paths = [
        str(uefi_dir),
        str(uefi_dir / 'Platforms/Xiaomi'),
        str(ROOT / 'boot/menu'),
        str(darwin_dir),
        str(uefi_dir / 'Mu_Basecore'),
        str(uefi_dir / 'Common/Mu'),
        str(uefi_dir / 'Common/Mu_OEM_Sample'),
        str(uefi_dir / 'Silicon/Qualcomm'),
        str(uefi_dir / 'Silicon/Silicium'),
        str(uefi_dir / 'Silicium-ACPI'),
        str(uefi_dir / 'Silicium-ACPI/Platforms/Xiaomi'),
        str(uefi_dir / 'Silicium-ACPI/Silicon/Qualcomm'),
    ]
    env['WORKSPACE'] = str(uefi_dir)
    env['EDK_TOOLS_PATH'] = str(uefi_dir / 'Mu_Basecore/BaseTools')
    env['PACKAGES_PATH'] = ':'.join(pkg_paths)
    env['CONF_PATH'] = str(uefi_dir / 'Conf')
    (uefi_dir / 'Conf').mkdir(exist_ok=True)

    defines = [
        f'FD_BASE={fw["fd_base"]:#x}',
        f'FD_SIZE={fw["fd_size"]:#x}',
        f'FD_BLOCKS={fw["fd_blocks"]:#x}',
        'ENABLE_SECUREBOOT=1',
        'DEVICE_MODEL=liuqin',
        'MEMORY_PROTECTION=TRUE',
        'SHIP_MODE=FALSE',
        f'BUILDID_STRING=liuqin-macos27-{ram_gb}gb',
    ]
    def_flags = ' '.join(f'-D {d}' for d in defines)
    cmd = (
        f'set -eu; '
        f'. "{uefi_dir}/Mu_Basecore/edksetup.sh" >/dev/null; '
        f'build -a AARCH64 -t CLANGPDB -b {target} -p Platforms/Xiaomi/liuqinPkg/liuqin.dsc '
        f'-n {os.cpu_count() or 4} {def_flags}'
    )
    subprocess.run(['bash', '-c', cmd], cwd=uefi_dir, env=env, check=True)

    fd = uefi_dir / f'Build/liuqinPkg/{target}_CLANGPDB/FV/SILICIUM_UEFI.fd'
    if not fd.is_file():
        raise FileNotFoundError(f'Expected UEFI FD not found: {fd}')
    out_dir.mkdir(parents=True, exist_ok=True)
    out_fd = out_dir / f'SILICIUM_UEFI-liuqin-{ram_gb}gb.fd'
    shutil.copy2(fd, out_fd)
    print(f'Built UEFI FD: {out_fd} ({out_fd.stat().st_size} bytes)')
    return out_fd


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--ram-gb', choices=('12', '8'), default='12')
    ap.add_argument('--target', choices=('RELEASE', 'DEBUG'), default='RELEASE')
    ap.add_argument('--work-dir', type=Path, default=Path('/tmp/liuqin-uefi-work'))
    ap.add_argument('--out-dir', type=Path, default=ROOT / 'out/uefi')
    ap.add_argument('--stage-only', action='store_true')
    args = ap.parse_args(argv)
    build_uefi(args.work_dir, args.ram_gb, args.target, args.out_dir, args.stage_only)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
