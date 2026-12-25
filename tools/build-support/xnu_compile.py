#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Real arm64e cross-compiler for XNU 12377.121.6 and Xiaomi Pad 6 Pro (liuqin) drivers on Linux.

Runs inside the open-source GHCR cross-build container (pins/kernel-build.lock.toml) or any Linux
host provisioned via tools/linux/setup-toolchain.py. Zero proprietary Apple SDK or Xcode required.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tomllib

ROOT = Path(__file__).resolve().parents[2]
KERNEL_LOCK = ROOT / 'pins/kernel.lock.toml'
APPLE_LOCK = ROOT / 'pins/apple.lock.toml'
DRIVERS_LOCK = ROOT / 'pins/drivers.lock.toml'
LINUX_TOOLS = ROOT / 'tools/linux'

# Compiler-rt profile & Apple Libc headers for libcc_kext.a (matching tools/linux/prepare-xnu.py).
LLVM_RT_COMMIT = '58c46bae21181fb4240cf964461bea738d96d50e'
LIBC_COMMIT = '899a3b2d52d95d75e05fb286a5e64975ec3de757'
PROFILE_SOURCES = (
    'InstrProfiling',
    'InstrProfilingBuffer',
    'InstrProfilingPlatformDarwin',
    'InstrProfilingWriter',
    'InstrProfilingInternal',
    'InstrProfilingVersionVar',
)

TRUSTCACHE_TAG = 'xnu-8796.101.5'

ISA_APPLE = '#if defined(__clang__) && ((defined(__apple_build_version__) && __apple_build_version__ > 5010000))\n'
ISA_ANY = '#if defined(__clang__) && (!defined(__apple_build_version__) || __apple_build_version__ > 5010000)\n'
SEEK_OLD = '''\tif (offset != lseek(fd, offset, SEEK_SET)) {
\t\terr = kErrorDiskFull;
\t} else {
\t\terr = kErrorNone;
\t}
'''
SEEK_NEW = '''\tif (offset != lseek(fd, offset, SEEK_SET)) {
\t\tstruct stat st;
\t\t/* Linux lseek() returns 0 on character devices such as /dev/null. */
\t\tif (0 == fstat(fd, &st) && S_ISCHR(st.st_mode)) {
\t\t\treturn kErrorNone;
\t\t}
\t\terr = kErrorDiskFull;
\t} else {
\t\terr = kErrorNone;
\t}
'''

ARM64E_EXTRA_FLAGS = (
    '-fptrauth-function-pointer-type-discrimination '
    '-mllvm -disable-atexit-based-global-dtor-lowering '
    '-D__ARM_ARCH_8_2__=1 -D__ARM_ARCH_8_3__=1'
)

DRIVER_WERROR_FLAGS = [
    '-Wall', '-Wextra', '-Werror',
    '-Wno-unused-parameter',
    '-Wno-deprecated-declarations',
    '-Wno-unused-variable',
    '-Wno-unnecessary-virtual-specifier',
    '-Wno-overriding-option',
    '-Wno-deprecated-enum-enum-conversion',
    '-Wno-deprecated-anon-enum-enum-conversion',
    '-Wno-c99-designator',
    '-Wno-reorder-init-list',
    '-Wno-missing-designated-field-initializers',
    '-Wno-unused-but-set-variable',
    '-Wno-unused-but-set-global',
    '-Wno-incompatible-sysroot',
]


def run(cmd: list[str | Path], cwd: Path | None = None, env: dict[str, str] | None = None) -> None:
    parts = [str(p) for p in cmd]
    print('+ ' + ' '.join(parts), flush=True)
    subprocess.run(parts, cwd=cwd, env=env, check=True)


def fetch_pinned(dest: Path, url: str, commit: str, sparse_paths: list[str] | None = None) -> None:
    if (dest / '.git').is_dir():
        head = subprocess.run(['git', '-C', str(dest), 'rev-parse', 'HEAD'], capture_output=True, text=True)
        if head.returncode == 0 and head.stdout.strip() == commit:
            return
        shutil.rmtree(dest)
    dest.parent.mkdir(parents=True, exist_ok=True)
    run(['git', 'init', '-q', dest])
    if sparse_paths:
        run(['git', '-C', dest, 'sparse-checkout', 'set', '--no-cone', *sparse_paths])
        run(['git', '-C', dest, 'fetch', '-q', '--depth', '1', '--filter=blob:none', url, commit])
    else:
        run(['git', '-C', dest, 'fetch', '-q', '--depth', '1', url, commit])
    run(['git', '-C', dest, 'checkout', '-q', '--force', 'FETCH_HEAD'])


def fetch_tag_sparse(dest: Path, url: str, tag: str, sparse_paths: list[str]) -> None:
    stamp = dest / '.liuqin-tag'
    if stamp.is_file() and stamp.read_text().strip() == tag:
        return
    shutil.rmtree(dest, ignore_errors=True)
    dest.parent.mkdir(parents=True, exist_ok=True)
    run(['git', 'init', '-q', dest])
    run(['git', '-C', dest, 'sparse-checkout', 'set', '--no-cone', *sparse_paths])
    run(['git', '-C', dest, 'fetch', '-q', '--depth', '1', '--filter=blob:none', url, f'refs/tags/{tag}'])
    run(['git', '-C', dest, 'checkout', '-q', '--force', 'FETCH_HEAD'])
    stamp.write_text(tag + '\n')


def build_env(work_dir: Path, toolchain: Path, jobs: int) -> dict[str, str]:
    clt = toolchain / 'CommandLineTools/usr'
    xctoolchain = toolchain / 'XcodeDefault.xctoolchain/usr'
    real_clang = toolchain / 'llvm/bin/clang'
    for req in (real_clang, clt / 'bin/ld', clt / 'bin/xnu-host-cc', clt / 'libexec/migcom',
                xctoolchain / 'bin/iig', Path('/usr/bin/xcrun')):
        if not req.exists():
            raise FileNotFoundError(
                f'Required XNU cross-toolchain binary missing: {req} '
                f'(run inside the GHCR container or via sudo tools/linux/setup-toolchain.py {toolchain})'
            )

    fakeroot = work_dir / 'fakeroot'
    cross_clang = real_clang
    ccache = shutil.which('ccache')
    if ccache:
        wrapper = work_dir / 'bin/ccache-clang'
        wrapper.parent.mkdir(parents=True, exist_ok=True)
        wrapper.write_text(f'#!/bin/sh\nexec "{ccache}" "{real_clang}" "$@"\n', encoding='utf-8')
        wrapper.chmod(0o755)
        cross_clang = wrapper

    env = os.environ.copy()
    env.update({
        'PATH': os.pathsep.join([str(clt / 'bin'), str(toolchain / 'bin'), env.get('PATH', '')]),
        'LC_ALL': 'C',
        'ZERO_AR_DATE': '1',
        'PLATFORM': 'iPhoneOS',
        'CLT_PREFIX': str(clt),
        'XCTOOLCHAIN_PREFIX': str(xctoolchain),
        'HOST_CC': str(clt / 'bin/xnu-host-cc'),
        'MIGCOM': str(clt / 'libexec/migcom'),
        'XNU_TOOLCHAIN_BIN': f'{clt / "bin"} {xctoolchain / "bin"}',
        'UNIXNU_SDKROOT': str(fakeroot),
        'KERNEL_SDKROOT': str(fakeroot),
        'UNIXNU_SDK_VERSION': '27.0',
        'UNIXNU_PLATFORM_PATH': str(fakeroot / 'Platforms/iPhoneOS.platform'),
        'CROSS_CLANG': str(cross_clang),
        'DARWIN_TRIPLE': 'arm64e-apple-ios27.0',
        'UNIXNU_XNU_ARCH': 'arm64e',
        'UNIXNU_IOS_VERSION': '27.0',
        'UNIXNU_KERNEL_DEPLOYMENT': '27.0',
        'CROSS_EXTRA_FLAGS': ARM64E_EXTRA_FLAGS,
        'CCC_OVERRIDE_OPTIONS': '# +-Wno-missing-designated-field-initializers +-Wno-unused-but-set-global',
        'XNU_AVAILABILITY_PL': str(fakeroot / 'usr/local/libexec/availability.pl'),
        'JOBS': str(jobs),
    })
    return env


def rewrite_xnu_for_linux(xnu_work: Path, fakeroot: Path) -> None:
    makesys = xnu_work / 'bsd/kern/makesyscalls.sh'
    text = makesys.read_text(encoding='utf-8')
    if '\\(sy_call_t *\\)' in text:
        makesys.write_text(text.replace('\\(sy_call_t *\\)', '(sy_call_t *)'), encoding='utf-8')

    isa = xnu_work / 'osfmk/arm64/corecrypto/arm64_isa_compatibility.h'
    text = isa.read_text(encoding='utf-8')
    if ISA_APPLE in text:
        isa.write_text(text.replace(ISA_APPLE, ISA_ANY), encoding='utf-8')

    kst = xnu_work / 'SETUP/kextsymboltool/kextsymboltool.c'
    text = kst.read_text(encoding='utf-8')
    if 'S_ISCHR' not in text:
        if text.count(SEEK_OLD) != 1:
            raise RuntimeError(f'{kst}: seekFile() body not found')
        text = text.replace(SEEK_OLD, SEEK_NEW)
        if '#include <sys/stat.h>' not in text:
            text = text.replace('#include <sys/types.h>', '#include <sys/types.h>\n#include <sys/stat.h>', 1)
        kst.write_text(text, encoding='utf-8')

    ptrauth_old = (
        '#define OS_PTRAUTH_SIGNED_PTR_AUTH_NULL(type) '
        '__ptrauth(ptrauth_key_process_independent_data, 1, '
        'ptrauth_string_discriminator(type), "authenticates-null-values")'
    )
    ptrauth_new = (
        '#if defined(__apple_build_version__)\n'
        + ptrauth_old + '\n'
        '#else\n'
        '#define OS_PTRAUTH_SIGNED_PTR_AUTH_NULL(type) '
        '__ptrauth(ptrauth_key_process_independent_data, 1, ptrauth_string_discriminator(type))\n'
        '#endif'
    )
    for rel in ('libkern/os/base.h', 'iokit/IOKit/IOCircularDataQueueImplementation.h'):
        hdr = xnu_work / rel
        if hdr.is_file():
            text = hdr.read_text(encoding='utf-8')
            if ptrauth_old in text and '#if defined(__apple_build_version__)\n' + ptrauth_old not in text:
                hdr.write_text(text.replace(ptrauth_old, ptrauth_new), encoding='utf-8')

    (fakeroot / 'usr/include').mkdir(parents=True, exist_ok=True)
    shutil.copy2(LINUX_TOOLS / 'TargetConditionals.h', fakeroot / 'usr/include/TargetConditionals.h')


def copy_tree(src: Path, dst: Path) -> None:
    dst.mkdir(parents=True, exist_ok=True)
    shutil.copytree(src, dst, dirs_exist_ok=True)


def prepare_xnu_and_fakeroot(work_dir: Path, env: dict[str, str], jobs: int) -> tuple[Path, Path]:
    klock = tomllib.loads(KERNEL_LOCK.read_text(encoding='utf-8'))['xnu']
    alock = tomllib.loads(APPLE_LOCK.read_text(encoding='utf-8'))['apple_oss_headers']

    src_dir = work_dir / 'sources'
    xnu_src = src_dir / 'xnu'
    xnu_work = work_dir / 'xnu-work'
    fakeroot = work_dir / 'fakeroot'
    fakeroot.mkdir(parents=True, exist_ok=True)

    # 1. Fetch pinned XNU and prepare patched worktree
    fetch_pinned(xnu_src, klock['url'], klock['commit'])
    series_file = ROOT / 'kernel/patches' / klock['version'] / 'series'
    if not series_file.is_file():
        raise FileNotFoundError(f'Missing XNU patch series: {series_file}')
    patches = [
        line.strip() for line in series_file.read_text(encoding='utf-8').splitlines()
        if line.strip() and not line.strip().startswith('#')
    ]
    patch_hash = hashlib.sha256()
    patch_hash.update(klock['commit'].encode())
    for rel in patches:
        p = series_file.parent / rel
        patch_hash.update(rel.encode())
        patch_hash.update(p.read_bytes())
    stamp_file = xnu_work / '.liuqin-patches-sha256'
    wanted_stamp = patch_hash.hexdigest()

    if not stamp_file.is_file() or stamp_file.read_text().strip() != wanted_stamp:
        shutil.rmtree(xnu_work, ignore_errors=True)
        run(['git', 'clone', '-q', '--shared', xnu_src, xnu_work])
        for rel in patches:
            run(['git', '-C', xnu_work, 'apply', str(series_file.parent / rel)])
        stamp_file.write_text(wanted_stamp + '\n')
        print(f'Applied {len(patches)} XNU patches cleanly into {xnu_work}', flush=True)

    # 2. Restore omitted EXTERNAL_HEADERS/TrustCache from Apple OSS (via git sparse checkout)
    tc_dest = xnu_work / 'EXTERNAL_HEADERS/TrustCache'
    if not (tc_dest / 'API.h').is_file():
        tc_src = src_dir / 'xnu-trustcache'
        tc_tag = klock.get('trustcache_tag', TRUSTCACHE_TAG)
        fetch_tag_sparse(tc_src, klock['url'], tc_tag, ['EXTERNAL_HEADERS/TrustCache'])
        copy_tree(tc_src / 'EXTERNAL_HEADERS/TrustCache', tc_dest)

    # 3. Apply Linux host source rewrites & install TargetConditionals.h
    rewrite_xnu_for_linux(xnu_work, fakeroot)

    # 4. Fetch Apple OSS header repos & stage AvailabilityVersions, libplatform, libdispatch
    for name in ('AvailabilityVersions', 'libplatform', 'libdispatch', 'libpthread', 'IOHIDFamily', 'IOStorageFamily', 'IONetworkingFamily', 'IOGraphics'):
        entry = alock[name]
        fetch_pinned(src_dir / name, entry['url'], entry['commit'])

    avail_pl = fakeroot / 'usr/local/libexec/availability.pl'
    if not avail_pl.is_file():
        avail_build = work_dir / 'build/availability'
        avail_build.mkdir(parents=True, exist_ok=True)
        run([
            'make', '-C', src_dir / 'AvailabilityVersions', 'install', f'-j{jobs}',
            f'OBJROOT={avail_build}', f'SYMROOT={avail_build}', f'DSTROOT={fakeroot}',
            f'CMAKE={shutil.which("cmake")}', f'NINJA={shutil.which("ninja")}',
        ], env=env)

    copy_tree(src_dir / 'libplatform/include', fakeroot / 'usr/local/include')
    copy_tree(src_dir / 'libplatform/private', fakeroot / 'usr/local/include')
    copy_tree(
        src_dir / 'libplatform/private/platform',
        fakeroot / 'System/Library/Frameworks/Kernel.framework/Versions/A/PrivateHeaders/platform',
    )

    os_out = fakeroot / 'usr/local/include/os'
    os_out.mkdir(parents=True, exist_ok=True)
    for hdr in sorted((src_dir / 'libdispatch/os').glob('*.h')):
        res = subprocess.run(
            ['unifdef', '-DKERNEL=1', '-DOS_FIREHOSE_SPI=1', '-DOS_VOUCHER_ACTIVITY_SPI_TYPES=1',
             '-UOS_VOUCHER_ACTIVITY_SPI', str(hdr)],
            capture_output=True,
        )
        if res.returncode not in (0, 1):
            raise RuntimeError(f'unifdef failed on {hdr}: {res.stderr.decode()}')
        dst = os_out / hdr.name
        if not dst.exists() or dst.read_bytes() != res.stdout:
            dst.write_bytes(res.stdout)

    # 5. Run XNU installhdrs into fakeroot
    hdrs_stamp = fakeroot / f'.xnu-{klock["version"]}-headers'
    if not hdrs_stamp.is_file():
        hdr_obj = work_dir / 'build/xnu/hdr-obj'
        hdr_sym = work_dir / 'build/xnu/hdr-sym'
        (hdr_obj / 'EXPORT_HDRS/libsa').mkdir(parents=True, exist_ok=True)
        (fakeroot / 'usr/local/include/kernel').mkdir(parents=True, exist_ok=True)
        mem_bytes = os.sysconf('SC_PHYS_PAGES') * os.sysconf('SC_PAGE_SIZE')
        run([
            'make', '-C', xnu_work, 'installhdrs',
            'SDKROOT=macosx', 'ARCH_CONFIGS=ARM64', 'MACHINE_CONFIGS=BCM2837',
            'KERNEL_CONFIGS=DEVELOPMENT',
            'RC_DARWIN_KERNEL_VERSION=25.5.0',
            f'RC_ProjectSourceVersion={klock["version"].removeprefix("xnu-")}',
            f'MAKEJOBS=-j{jobs}',
            f'OBJROOT={hdr_obj}', f'SYMROOT={hdr_sym}', f'DSTROOT={fakeroot}',
            'TIGHTBEAMC=tightbeamc-not-supported', 'BUILD_DSYM=0',
            f'MEMORY_SIZE={mem_bytes}',
            f'SYSCTL_HW_PHYSICALCPU={jobs}', f'SYSCTL_HW_LOGICALCPU={jobs}',
        ], env=env)
        hdrs_stamp.write_text(wanted_stamp + '\n')

    # 6. Build libfirehose_kernel.a for arm64e-apple-ios27.0
    firehose_a = fakeroot / 'usr/local/lib/kernel/libfirehose_kernel.a'
    if not firehose_a.is_file():
        fh_obj = work_dir / 'build/firehose/firehose_buffer.o'
        fh_obj.parent.mkdir(parents=True, exist_ok=True)
        firehose_a.parent.mkdir(parents=True, exist_ok=True)
        (fakeroot / 'usr/local/include/kernel/os').mkdir(parents=True, exist_ok=True)
        ld_dir = src_dir / 'libdispatch'
        run([
            'xcrun', '--sdk', 'iphoneos', 'clang',
            '-target', 'arm64e-apple-ios27.0', '-std=gnu11', '-Os', '-g',
            '-mkernel', '-nostdinc', '-Wno-packed',
            '-DKERNEL=1', '-DDISPATCH_USE_DTRACE=0',
            '-DOS_ATOMIC_CONFIG_MEMORY_ORDER_DEPENDENCY=1',
            '-DOS_ATOMIC_CONFIG_STARVATION_FREE_ONLY=0',
            '-I', ld_dir,
            '-I', fakeroot / 'System/Library/Frameworks/Kernel.framework/PrivateHeaders',
            '-I', fakeroot / 'System/Library/Frameworks/Kernel.framework/Headers',
            '-I', fakeroot / 'usr/local/include/os',
            '-I', fakeroot / 'usr/local/include/firehose',
            '-I', fakeroot / 'usr/include',
            '-I', fakeroot / 'usr/local/include',
            '-I', xnu_work / 'EXTERNAL_HEADERS',
            '-c', ld_dir / 'src/firehose/firehose_buffer.c',
            '-o', fh_obj,
        ], env=env)
        run(['xcrun', 'libtool', '-static', '-o', firehose_a, fh_obj], env=env)
        fh_priv = fakeroot / 'usr/local/include/kernel/os/firehose_buffer_private.h'
        res = subprocess.run(
            ['unifdef', '-DKERNEL=1', '-DOS_FIREHOSE_SPI=1', '-DOS_VOUCHER_ACTIVITY_SPI_TYPES=1',
             '-UOS_VOUCHER_ACTIVITY_SPI', str(ld_dir / 'os/firehose_buffer_private.h')],
            capture_output=True,
        )
        if res.returncode not in (0, 1):
            raise RuntimeError(f'unifdef firehose failed: {res.stderr.decode()}')
        fh_priv.write_bytes(res.stdout)

    # 7. Build libcc_kext.a for arm64e-apple-ios27.0
    cc_kext_a = fakeroot / 'usr/local/lib/kernel/libcc_kext.a'
    if not cc_kext_a.is_file():
        rt_dir = src_dir / 'llvm-compiler-rt'
        libc_dir = src_dir / 'Libc'
        fetch_pinned(
            rt_dir, 'https://github.com/llvm/llvm-project.git', LLVM_RT_COMMIT,
            ['compiler-rt/lib/profile', 'compiler-rt/include/profile'],
        )
        fetch_pinned(
            libc_dir, 'https://github.com/apple-oss-distributions/Libc.git', LIBC_COMMIT,
            ['include'],
        )
        cc_objs = work_dir / 'build/cc_kext'
        cc_objs.mkdir(parents=True, exist_ok=True)
        objs: list[Path] = []
        for name in PROFILE_SOURCES:
            out_o = cc_objs / f'{name}.o'
            run([
                'xcrun', 'clang', '-target', 'arm64e-apple-ios27.0', '-arch', 'arm64e',
                '-isysroot', fakeroot, '-mkernel', '-DKERNEL_USE', '-O3', '-fPIC', '-w',
                '-I', rt_dir / 'compiler-rt/include',
                '-I', fakeroot / 'System/Library/Frameworks/Kernel.framework/Headers',
                '-idirafter', libc_dir / 'include',
                '-idirafter', xnu_work / 'libsyscall/wrappers',
                '-c', rt_dir / f'compiler-rt/lib/profile/{name}.c',
                '-o', out_o,
            ], env=env)
            objs.append(out_o)
        run(['xcrun', 'libtool', '-static', '-o', cc_kext_a, *objs], env=env)

    # 8. Build weak bootstrap archive for optional board/verified-root hooks in standalone XNU link
    stubs_a = fakeroot / 'usr/local/lib/kernel/libliuqin_bootstrap_stubs.a'
    if not stubs_a.is_file():
        stubs_dir = work_dir / 'build/bootstrap_stubs'
        stubs_dir.mkdir(parents=True, exist_ok=True)
        stubs_c = stubs_dir / 'liuqin_bootstrap_stubs.c'
        stubs_o = stubs_dir / 'liuqin_bootstrap_stubs.o'
        stubs_c.write_text(
            '/* Weak fallback definitions for standalone XNU 12377.121.6 link;\n'
            ' * overridden by strong board & VerifiedRoot archives at final prelink. */\n'
            '#include <stdint.h>\n'
            'typedef int32_t dev_t;\n'
            '__attribute__((weak)) volatile int native_owner_root_accepted = 0;\n'
            '__attribute__((weak)) volatile dev_t native_owner_root_mount_device = -1;\n'
            '__attribute__((weak)) void native_exit_trace(int pid, const char *name, int status) {\n'
            '    (void)pid; (void)name; (void)status;\n'
            '}\n',
            encoding='utf-8',
        )
        run([
            'xcrun', 'clang', '-target', 'arm64e-apple-ios27.0', '-arch', 'arm64e',
            '-mkernel', '-Os', '-c', stubs_c, '-o', stubs_o,
        ], env=env)
        run(['xcrun', 'libtool', '-static', '-o', stubs_a, stubs_o], env=env)

    return xnu_work, fakeroot


def build_kernel(work_dir: Path, out_dir: Path, toolchain: Path, jobs: int) -> Path:
    klock = tomllib.loads(KERNEL_LOCK.read_text(encoding='utf-8'))['xnu']
    env = build_env(work_dir, toolchain, jobs)
    xnu_work, fakeroot = prepare_xnu_and_fakeroot(work_dir, env, jobs)

    objroot = work_dir / 'build/xnu/ios-obj'
    symroot = work_dir / 'build/xnu/ios-sym'
    dstroot = work_dir / 'build/xnu/ios-dst'
    mach_dir = objroot / 'DEVELOPMENT_ARM64_BCM2837'
    extra_cflags = (
        '-Wno-reserved-identifier -Wno-pre-c11-compat -Wno-missing-designated-field-initializers '
        '-Wno-suggest-override -Wno-unnecessary-virtual-specifier -Wno-suggest-destructor-override '
        '-Wno-ms-bitfield-padding -DXNU_NATIVE_PAN=1 -DXNU_BOOT_PROGRESS=0'
    )
    patch_stamp = (xnu_work / '.liuqin-patches-sha256').read_text(encoding='utf-8').strip()
    kernel_stamp = hashlib.sha256(
        (patch_stamp + '|' + ARM64E_EXTRA_FLAGS + '|' + extra_cflags).encode()
    ).hexdigest()
    kernel_stamp_file = mach_dir / '.liuqin-kernel-sha256'
    kernel_bin = mach_dir / 'mach.development.bcm2837.unstripped'
    c_rec_path = mach_dir / 'bsd/DEVELOPMENT/bsd_init.o.json'
    cxx_rec_path = mach_dir / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'

    if (kernel_bin.is_file() and c_rec_path.is_file() and cxx_rec_path.is_file() and
            kernel_stamp_file.is_file() and kernel_stamp_file.read_text(encoding='utf-8').strip() == kernel_stamp):
        print(f'CACHE HIT: reusing prebuilt arm64e XNU kernel ({kernel_bin})', flush=True)
    else:
        mem_bytes = os.sysconf('SC_PHYS_PAGES') * os.sysconf('SC_PAGE_SIZE')
        cmd = [
            'make', '-C', xnu_work, 'build',
            'SDKROOT=iphoneos',
            'ARCH_CONFIGS=ARM64',
            'MACHINE_CONFIGS=BCM2837',
            'KERNEL_CONFIGS=DEVELOPMENT',
            'ARCH_STRING_FOR_CURRENT_MACHINE_CONFIG=arm64e',
            'LARGE_MEMORY_DEFINE=-UARM_LARGE_MEMORY',
            'ARM64_LINK_ADDR=0xfffffff007004000',
            'ARM64_PLKSEG_ADDR=0xfffffff004004000',
            'DEPLOYMENT_TARGET_FLAGS=-miphoneos-version-min=27.0 -DXNU_TARGET_OS_OSX',
            'DEPLOYMENT_LINKER_FLAGS=-Wl,-ios_version_min,27.0',
            'RC_DARWIN_KERNEL_VERSION=25.5.0',
            f'RC_ProjectSourceVersion={klock["version"].removeprefix("xnu-")}',
            'BUILD_LTO=0', 'BOUND_CHECKS=0', 'BUILD_WERROR=0',
            f'MAKEJOBS=-j{jobs}',
            f'CFLAGS_EXTRA={extra_cflags}',
            'XNU_KERNEL_CHAINED_FIXUPS=1',
            'copyio.o_CFLAGS_ADD=-march=armv8.1-a',
            'pcb.o_CFLAGS_ADD=-march=armv8.1-a',
            'platform_tests.o_CFLAGS_ADD=-march=armv8.1-a',
            'TIGHTBEAMC=tightbeamc-not-supported', 'BUILD_DSYM=0',
            f'MEMORY_SIZE={mem_bytes}',
            f'SYSCTL_HW_PHYSICALCPU={jobs}', f'SYSCTL_HW_LOGICALCPU={jobs}',
            f'LD_KERNEL_LIBS={fakeroot / "usr/local/lib/kernel/libcc_kext.a"}',
            f'LD_KERNEL_ARCHIVES=-L{fakeroot / "usr/local/lib/kernel"} -lfirehose_kernel -lliuqin_bootstrap_stubs',
            f'OBJROOT={objroot}', f'SYMROOT={symroot}', f'DSTROOT={dstroot}',
        ]
        run(cmd, env=env)
        if not kernel_bin.is_file():
            kernel_bin = mach_dir / 'mach.development.bcm2837'
        if not kernel_bin.is_file():
            raise FileNotFoundError(f'Built XNU kernel Mach-O not found under {mach_dir}')
        kernel_stamp_file.write_text(kernel_stamp + '\n', encoding='utf-8')

    out_dir.mkdir(parents=True, exist_ok=True)
    out_kernel = out_dir / 'kernel.development.arm64e'
    shutil.copy2(kernel_bin, out_kernel)
    lipo = subprocess.check_output(['xcrun', 'lipo', '-info', str(out_kernel)], env=env, text=True).strip()
    digest = hashlib.sha256(out_kernel.read_bytes()).hexdigest()
    print(f'PASS: built XNU kernel {out_kernel} ({out_kernel.stat().st_size} bytes) sha256={digest} [{lipo}]', flush=True)
    return out_kernel


def make_cmd_from_recipe(recipe: dict, src: Path, out_o: Path, extra_flags: list[str], prepend_flags: list[str] | None = None) -> list[str]:
    cmd: list[str] = []
    args: list[str] = recipe['arguments']
    i = 0
    while i < len(args):
        v = args[i]
        if v == recipe['file']:
            cmd.append(str(src))
        elif v == '-o':
            cmd += ['-o', str(out_o)]
            i += 1
        elif v in ('-MF', '-MT', '-MJ', '-MQ'):
            i += 1
        elif v == '-Xclang' and i + 1 < len(args) and args[i + 1].startswith('-W'):
            i += 1
        elif v.startswith(('-fsanitize-ignorelist=', '-fsanitize-blacklist=', '-fsanitize-coverage-ignorelist=')):
            if Path(v.split('=', 1)[1]).is_file():
                cmd.append(v)
        elif not v.startswith('-W') and v not in ('-MD', '-MMD', '-MP'):
            cmd.append(v)
        i += 1
    if prepend_flags:
        cmd[1:1] = prepend_flags
    cmd += extra_flags
    return cmd


def load_compile_record(path: Path) -> dict:
    raw = path.read_text(encoding='utf-8').strip().rstrip(',')
    return json.JSONDecoder().raw_decode(raw)[0]


def fetch_driver_deps(work_dir: Path) -> dict[str, Path]:
    dlock = tomllib.loads(DRIVERS_LOCK.read_text(encoding='utf-8'))
    deps_dir = work_dir / 'driver-deps'
    paths: dict[str, Path] = {}
    needed = (
        ('drivers', 'QcomGeniSpi'),
        ('drivers', 'ShengNovatekTouch'),
        ('drivers', 'Adreno740'),
        ('drivers', 'QcaBluetooth'),
        ('drivers', 'Ath12kWifi'),
        ('kits', 'AdrenoFirmware'),
        ('kits', 'AdrenoPM4'),
        ('kits', 'ArmSmmu4K'),
        ('kits', 'Sm8550Common'),
    )
    for group, name in needed:
        entry = dlock[group][name]
        dst = deps_dir / name
        fetch_pinned(dst, entry['url'], entry['commit'])
        paths[name] = dst
    return paths


def build_drivers(work_dir: Path, out_dir: Path, toolchain: Path, jobs: int) -> Path:
    klock = tomllib.loads(KERNEL_LOCK.read_text(encoding='utf-8'))['xnu']
    env = build_env(work_dir, toolchain, jobs)
    xnu_work = work_dir / 'xnu-work'
    fakeroot = work_dir / 'fakeroot'
    objroot = work_dir / 'build/xnu/ios-obj'
    symroot = work_dir / 'build/xnu/ios-sym'
    dstroot = work_dir / 'build/xnu/ios-dst'
    mach_dir = objroot / 'DEVELOPMENT_ARM64_BCM2837'
    c_rec_path = mach_dir / 'bsd/DEVELOPMENT/bsd_init.o.json'
    cxx_rec_path = mach_dir / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
    if not c_rec_path.is_file() or not cxx_rec_path.is_file():
        raise FileNotFoundError(
            f'Missing XNU compile records under {mach_dir}; run "tools/build kernel" first'
        )
    export_hdrs = objroot / 'EXPORT_HDRS'
    kasan_denylist = objroot / 'san/kasan-denylist-arm64'
    if not (export_hdrs / 'libsa/string.h').is_file() or not kasan_denylist.is_file():
        print('Regenerating XNU EXPORT_HDRS and san denylist for cached prebuilt kernel...', flush=True)
        (export_hdrs / 'libsa').mkdir(parents=True, exist_ok=True)
        mem_bytes = os.sysconf('SC_PHYS_PAGES') * os.sysconf('SC_PAGE_SIZE')
        run([
            'make', '-C', xnu_work, 'exporthdrs',
            'SDKROOT=iphoneos',
            'ARCH_CONFIGS=ARM64',
            'MACHINE_CONFIGS=BCM2837',
            'KERNEL_CONFIGS=DEVELOPMENT',
            'ARCH_STRING_FOR_CURRENT_MACHINE_CONFIG=arm64e',
            'DEPLOYMENT_TARGET_FLAGS=-miphoneos-version-min=27.0 -DXNU_TARGET_OS_OSX',
            'RC_DARWIN_KERNEL_VERSION=25.5.0',
            f'RC_ProjectSourceVersion={klock["version"].removeprefix("xnu-")}',
            f'MAKEJOBS=-j{jobs}',
            'TIGHTBEAMC=tightbeamc-not-supported', 'BUILD_DSYM=0',
            f'MEMORY_SIZE={mem_bytes}',
            f'SYSCTL_HW_PHYSICALCPU={jobs}', f'SYSCTL_HW_LOGICALCPU={jobs}',
            f'OBJROOT={objroot}', f'SYMROOT={symroot}', f'DSTROOT={dstroot}',
        ], env=env)
    c_rec = load_compile_record(c_rec_path)
    cxx_rec = load_compile_record(cxx_rec_path)
    deps = fetch_driver_deps(work_dir)
    ar_bin = toolchain / 'CommandLineTools/usr/bin/ar'
    lipo_bin = toolchain / 'CommandLineTools/usr/bin/lipo'
    nm_bin = toolchain / 'CommandLineTools/usr/bin/nm'

    # Stage IOHIDFamily, IOGraphics, and IONetworkingFamily headers (ABI-checked by KeyboardCover.cpp and LiuqinIdentityEthernet.cpp).
    hid_src = work_dir / 'sources/IOHIDFamily'
    gfx_src = work_dir / 'sources/IOGraphics'
    hid_inc = work_dir / 'build/drivers/hid-include'
    for src_sub, rel_dst in (
        (hid_src / 'IOHIDFamily', 'IOKit/hid'),
        (hid_src / 'IOHIDSystem/IOKit/hidsystem', 'IOKit/hidsystem'),
        (gfx_src / 'IOGraphicsFamily/IOKit/graphics', 'IOKit/graphics'),
    ):
        dst_sub = hid_inc / rel_dst
        dst_sub.mkdir(parents=True, exist_ok=True)
        for h in src_sub.glob('*.h'):
            shutil.copy2(h, dst_sub / h.name)
    shutil.copy2(fakeroot / 'usr/include/TargetConditionals.h', hid_inc / 'TargetConditionals.h')

    # Generate HIDDriverKit/IOHIDDevice.h from Apple OSS IOHIDFamily/HIDDriverKit/IOHIDDevice.iig using iig.
    hid_dkit_dst = hid_inc / 'HIDDriverKit'
    hid_dkit_dst.mkdir(parents=True, exist_ok=True)
    shutil.copy2(hid_src / 'IOHIDFamily/IOHIDDeviceTypes.h', hid_dkit_dst / 'IOHIDDeviceTypes.h')
    hid_iig_hdr = hid_dkit_dst / 'IOHIDDevice.h'
    hid_iig_impl = work_dir / 'build/drivers/IOHIDDevice.iig.cpp'
    if not hid_iig_hdr.is_file():
        run([
            'xcrun', 'iig',
            '--def', hid_src / 'HIDDriverKit/IOHIDDevice.iig',
            '--header', hid_iig_hdr,
            '--impl', hid_iig_impl,
            '--framework-name', 'HIDDriverKit',
            '--',
            '-I', hid_inc,
            '-I', xnu_work / 'iokit',
            '-I', xnu_work / 'osfmk',
            '-I', xnu_work / 'bsd',
            '-I', mach_dir / 'bsd',
            '-I', xnu_work / 'EXTERNAL_HEADERS',
            '-I', work_dir / 'sources/libpthread/include',
            '-idirafter', fakeroot / 'usr/include',
            '-idirafter', fakeroot / 'usr/local/include',
            '-isysroot', fakeroot,
            '--target=arm64e-apple-driverkit25.0',
            '-x', 'c++', '-std=gnu++2b',
            '-D__IIG=1', '-DDRIVERKIT_PRIVATE=1', '-DPRIVATE_WIFI_ONLY=1', '-DXNU_PLATFORM_DriverKit=1',
        ], env=env)

    net_src = work_dir / 'sources/IONetworkingFamily'
    net_inc = work_dir / 'build/drivers/net-include'
    net_dst = net_inc / 'IOKit/network'
    net_dst.mkdir(parents=True, exist_ok=True)
    for h in net_src.glob('*.h'):
        shutil.copy2(h, net_dst / h.name)
    shutil.copy2(fakeroot / 'usr/include/TargetConditionals.h', net_inc / 'TargetConditionals.h')

    kfw_headers = fakeroot / 'System/Library/Frameworks/Kernel.framework/Versions/A/Headers'
    failures: list[str] = []

    def compile_archive(
        archive_name: str,
        sources: list[Path],
        include_dirs: list[Path],
        prepend_includes: list[Path] | None = None,
        extra_defines: list[str] | None = None,
    ) -> dict | None:
        stage = work_dir / 'build/drivers' / archive_name.removesuffix('.a')
        stage.mkdir(parents=True, exist_ok=True)
        objs: list[Path] = []
        inc_flags: list[str] = []
        for d in include_dirs:
            inc_flags += ['-I', str(d)]
        inc_flags += ['-I', str(xnu_work / 'osfmk'), '-idirafter', str(kfw_headers)]
        prep_flags: list[str] = []
        for d in (prepend_includes or []):
            prep_flags += ['-I', str(d)]
        extra = inc_flags + (extra_defines or []) + DRIVER_WERROR_FLAGS
        archive_ok = True

        for src in sources:
            rec = c_rec if src.suffix == '.c' else cxx_rec
            out_o = stage / f'{src.stem}.o'
            cmd = make_cmd_from_recipe(rec, src, out_o, extra, prepend_flags=prep_flags)
            print(f'  [arm64e] {archive_name}: {src.relative_to(ROOT) if src.is_relative_to(ROOT) else src.name}', flush=True)
            res = subprocess.run(cmd, cwd=rec['directory'], env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            if res.returncode != 0:
                msg = f'Compile failed for {src}:\n{res.stdout[-4000:]}'
                print(msg, file=sys.stderr, flush=True)
                failures.append(msg)
                archive_ok = False
                continue
            objs.append(out_o)

        if not archive_ok:
            return None

        out_dir.mkdir(parents=True, exist_ok=True)
        archive = out_dir / archive_name
        archive.unlink(missing_ok=True)
        run([ar_bin, 'rcs', archive, *objs], env=env)
        lipo = subprocess.check_output([str(lipo_bin), '-info', str(archive)], env=env, text=True).strip()
        if 'arm64e' not in lipo:
            raise RuntimeError(f'{archive} is not arm64e: {lipo}')
        defined = [
            line for line in subprocess.check_output([str(nm_bin), '-gU', str(archive)], env=env, text=True).splitlines()
            if line.strip() and not line.endswith(':')
        ]
        sha = hashlib.sha256(archive.read_bytes()).hexdigest()
        print(f'PASS: {archive_name} ({len(objs)} objects, {len(defined)} globals, {archive.stat().st_size} bytes, {lipo})', flush=True)
        return {
            'archive': archive_name,
            'objects': [o.name for o in objs],
            'defined_globals': len(defined),
            'bytes': archive.stat().st_size,
            'sha256': sha,
            'lipo': lipo,
        }

    manifest: list[dict] = []

    # 1. Input & Backlight (GeniI2c, Wn8030, Keyboard, Dual-Panel Touch, Buttons, Backlight, KeyboardCover, SPI, Novatek)
    manifest.append(compile_archive(
        'libLiuqinInput.a',
        sources=[
            ROOT / 'drivers/common/geni/GeniI2c.c',
            ROOT / 'drivers/board/liuqin/input/Wn8030.c',
            ROOT / 'drivers/board/liuqin/input/LiuqinKeyboard.cpp',
            ROOT / 'drivers/board/liuqin/input/LiuqinTouch.cpp',
            ROOT / 'drivers/board/liuqin/input/LiuqinButtons.cpp',
            ROOT / 'drivers/board/liuqin/input/KeyboardCover.cpp',
            ROOT / 'drivers/board/liuqin/backlight/LiuqinBacklight.cpp',
            deps['QcomGeniSpi'] / 'GeniSpi.c',
            deps['ShengNovatekTouch'] / 'NvtProtocol.c',
        ],
        prepend_includes=[hid_inc],
        include_dirs=[
            ROOT / 'drivers/common/geni',
            ROOT / 'drivers/common/smmu',
            ROOT / 'drivers/board/liuqin/input',
            ROOT / 'drivers/board/liuqin/backlight',
            deps['QcomGeniSpi'],
            deps['ShengNovatekTouch'],
        ],
    ))

    # 2. SM8475 Adreno 730.1 GPU & SMMU 4K Streams
    manifest.append(compile_archive(
        'libLiuqinGpu.a',
        sources=[
            ROOT / 'drivers/common/smmu/LiuqinSmmu4KStreams.c',
            ROOT / 'drivers/soc/gpu/adreno730/LiuqinGmu.c',
            ROOT / 'drivers/soc/gpu/adreno730/LiuqinGmuVotes.c',
            ROOT / 'drivers/soc/gpu/adreno730/LiuqinGpuBringup.cpp',
        ],
        include_dirs=[
            ROOT / 'drivers/soc/gpu/adreno730/headers',
            ROOT / 'drivers/soc/gpu/adreno730',
            deps['Sm8550Common'] / 'kits/Sm8550Platform',
            deps['AdrenoFirmware'],
            deps['AdrenoPM4'],
            deps['ArmSmmu4K'],
            deps['Adreno740'],
        ],
        extra_defines=['-DNATIVE_GPU_BUILD_ID=0x4c495551494e3733ULL'],
    ))

    # 3. WCN6855 Power, Bluetooth UART20, Wi-Fi PCIe0/Apple80211 Net/Firmware, and IO80211 Identity Controller
    manifest.append(compile_archive(
        'libLiuqinWirelessBoard.a',
        sources=[
            ROOT / 'drivers/common/wcn/LiuqinWcnPower.cpp',
            ROOT / 'drivers/soc/bluetooth/wcn6855/LiuqinBluetooth.cpp',
            ROOT / 'drivers/soc/wifi/wcn6855/LiuqinWifiPcie.cpp',
            ROOT / 'drivers/soc/wifi/wcn6855/LiuqinWifiNet.cpp',
            ROOT / 'drivers/soc/wifi/wcn6855/LiuqinWifiFirmware.c',
            ROOT / 'drivers/soc/network/identity/LiuqinIdentityEthernet.cpp',
        ],
        prepend_includes=[net_inc],
        include_dirs=[
            ROOT / 'drivers/common/wcn',
            ROOT / 'drivers/common/smmu',
            ROOT / 'drivers/soc/bluetooth/wcn6855',
            ROOT / 'drivers/soc/wifi/wcn6855',
            ROOT / 'drivers/soc/network/identity',
            deps['QcaBluetooth'] / 'include',
            deps['Ath12kWifi'] / 'include',
        ],
    ))

    # 4. Phase 2 SM8475 IPCC + SMEM v12 + GLINK SMEM Shared-Memory IPC Bus
    manifest.append(compile_archive(
        'libLiuqinIpc.a',
        sources=[
            ROOT / 'drivers/common/ipc/QcomIpcc.c',
            ROOT / 'drivers/common/ipc/QcomSmem.c',
            ROOT / 'drivers/common/ipc/QcomGlinkSmem.c',
        ],
        include_dirs=[
            ROOT / 'drivers/common/ipc',
        ],
    ))

    # 5. Phase 2 SM8475 ADSP AudioReach + Dual-Bus 4x CS35L41 Codec + WCD9380 Mic + Bus Glue
    manifest.append(compile_archive(
        'libLiuqinAudio.a',
        sources=[
            ROOT / 'drivers/soc/audio/sm8475/LiuqinAudioReach.c',
            ROOT / 'drivers/soc/audio/sm8475/LiuqinAudioDriver.cpp',
            ROOT / 'drivers/soc/audio/sm8475/LiuqinCs35l41Bus.c',
            ROOT / 'drivers/soc/audio/sm8475/LiuqinAudioBusGlue.cpp',
        ],
        include_dirs=[
            ROOT / 'drivers/soc/audio/sm8475',
            ROOT / 'drivers/common/ipc',
            ROOT / 'drivers/common/geni',
            ROOT / 'drivers/soc/power/sm8475',
        ],
    ))

    # 6. Phase 2 SM8475 ADSP PAS1 + PMIC GLINK Battery/Charging + DVFS + platform-sleep=1
    manifest.append(compile_archive(
        'libLiuqinPower.a',
        sources=[
            ROOT / 'drivers/soc/power/sm8475/LiuqinPmicGlink.c',
            ROOT / 'drivers/soc/power/sm8475/LiuqinPowerManager.cpp',
        ],
        include_dirs=[
            ROOT / 'drivers/soc/power/sm8475',
        ],
    ))

    # 7. Phase 3 SM8475 Dual-LM Zero-Copy Display Pipeline + Native KTZ8866 CIE-1931 Brightness Bridge
    manifest.append(compile_archive(
        'libLiuqinDisplayBridge.a',
        sources=[
            ROOT / 'drivers/soc/display/dpu/LiuqinDisplayPipeline.c',
            ROOT / 'drivers/board/liuqin/backlight/LiuqinDisplayBacklightBridge.cpp',
        ],
        include_dirs=[
            ROOT / 'drivers/soc/display/dpu',
            ROOT / 'drivers/board/liuqin/backlight',
        ],
    ))

    # 8. Phase 5 SM8475 USB 3.0 (DWC3 + QMP PHY + NXP eUSB2) + FSA4480 + PMIC GLINK UCSI/DP Alt Mode
    manifest.append(compile_archive(
        'libLiuqinUsbDp.a',
        sources=[
            ROOT / 'drivers/soc/usb/sm8475/LiuqinUsbTypeC.c',
            ROOT / 'drivers/soc/usb/sm8475/LiuqinUsbDpDriver.cpp',
        ],
        include_dirs=[
            ROOT / 'drivers/soc/usb/sm8475',
            ROOT / 'drivers/common/geni',
        ],
    ))

    # 9. Phase 5 SM8475 SLPI Auto-Rotation/ALS Sensors + AppleAuthStore Persistent Identity Bridge
    manifest.append(compile_archive(
        'libLiuqinSensorsAuth.a',
        sources=[
            ROOT / 'drivers/soc/sensors/sm8475/LiuqinSlpiSensors.c',
            ROOT / 'drivers/soc/auth/LiuqinAuthIdentity.c',
            ROOT / 'drivers/soc/sensors/sm8475/LiuqinSensorsAuthDriver.cpp',
        ],
        include_dirs=[
            ROOT / 'drivers/soc/sensors/sm8475',
            ROOT / 'drivers/soc/auth',
        ],
    ))

    # 10. Phase 3 Adreno 730.1 TurnipMetal Direct-Dispatch PM4 Ring + 2 MiB GMEM/UBWC 4.0 Bridge
    manifest.append(compile_archive(
        'libLiuqinTurnipMetal.a',
        sources=[
            ROOT / 'drivers/soc/gpu/turnip_metal/LiuqinTurnipRing.c',
            ROOT / 'drivers/soc/gpu/turnip_metal/LiuqinTurnipMetalBridge.cpp',
        ],
        include_dirs=[
            ROOT / 'drivers/soc/gpu/turnip_metal',
        ],
    ))

    # 11. Phase 5 SM8475 Iris2 / VPU2 Hardware Video Codec (HFI v6 + UBWC 4.0 VideoToolbox)
    manifest.append(compile_archive(
        'libLiuqinVideo.a',
        sources=[
            ROOT / 'drivers/soc/video/sm8475/LiuqinIris2.c',
            ROOT / 'drivers/soc/video/sm8475/LiuqinVideoDriver.cpp',
        ],
        include_dirs=[
            ROOT / 'drivers/soc/video/sm8475',
        ],
    ))

    # 12. Phase 5 SM8475 Dual Camera (S5KJN1 50MP + IMX596 20MP) CAMSS / CCI v2 / Privacy Interlock
    manifest.append(compile_archive(
        'libLiuqinCamera.a',
        sources=[
            ROOT / 'drivers/soc/camera/sm8475/LiuqinCameraCamss.c',
            ROOT / 'drivers/soc/camera/sm8475/LiuqinCameraDriver.cpp',
        ],
        include_dirs=[
            ROOT / 'drivers/soc/camera/sm8475',
        ],
    ))

    if failures:
        raise RuntimeError(f'{len(failures)} driver translation unit(s) failed to compile (see errors above)')

    manifest_path = out_dir / 'drivers-manifest.json'
    manifest_path.write_text(json.dumps(manifest, indent=2) + '\n', encoding='utf-8')
    print(f'Wrote driver build manifest: {manifest_path}', flush=True)
    return manifest_path


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest='cmd', required=True)
    for name in ('kernel', 'drivers', 'all'):
        p = sub.add_parser(name)
        p.add_argument('--work-dir', type=Path, default=Path('/tmp/liuqin-xnu-build'))
        p.add_argument('--out-dir', type=Path, default=ROOT / 'out/kernel')
        p.add_argument('--toolchain', type=Path, default=Path(os.environ.get('UNIXNU_TOOLCHAIN', '/opt/apple-toolchain')))
        p.add_argument('-j', '--jobs', type=int, default=os.cpu_count() or 4)
    args = ap.parse_args(argv)

    if args.cmd in ('kernel', 'all'):
        build_kernel(args.work_dir, args.out_dir, args.toolchain, args.jobs)
    if args.cmd in ('drivers', 'all'):
        build_drivers(args.work_dir, args.out_dir, args.toolchain, args.jobs)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
