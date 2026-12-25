#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Cloud kernelcache prelink & full upstream driver stack pipeline for UniXNU-liuqin.

Provides four subcommands grounded in pins/*.lock.toml and kernel/config/prelink-26C5035r.toml:
  - inventory:    Build deterministic prelink dependency graph and audit cross-archive symbol contracts.
  - compile-core: Fetch/patch pinned upstream UniXNU drivers/kits and cross-compile libLiuqinDisplay.a,
                  libLiuqinStorage.a, and core arm64e upstream kernel archives inside the GHCR container.
  - prelink:      Validate user-supplied Apple 26C5035r kernelcache SHA-256, apply XnuPrelink.patch,
                  run XnuPrelink emit_prelink.py, optionally compress/wrap LZFSE+IM4P, and write reports.
  - verify-macho: Pure-Python structural validator for 64-bit arm64e Mach-O, BSD static archives
                  (!<arch>), universal FAT binaries, IM4P DER containers, and LZFSE (bvx2) streams.

Apple proprietary binaries (IPSW / base kernelcache) are NEVER embedded or committed; they are
strictly user-provided runtime inputs verified against pins/apple.lock.toml SHA-256.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import tomllib
from typing import Any

ROOT = Path(__file__).resolve().parents[2]
KERNEL_LOCK = ROOT / 'pins/kernel.lock.toml'
APPLE_LOCK = ROOT / 'pins/apple.lock.toml'
DRIVERS_LOCK = ROOT / 'pins/drivers.lock.toml'
KERNEL_BUILD_LOCK = ROOT / 'pins/kernel-build.lock.toml'
PRELINK_CONFIG = ROOT / 'kernel/config/prelink-26C5035r.toml'
PATCH_SERIES = ROOT / 'kernel/patches/xnu-12377.121.6/series'
LINUX_TOOLS = ROOT / 'tools/linux'
AES_BINDINGS_S = ROOT / 'tools/data/native-aes-original-bindings.S'
ACCEL_ABI_JSON = ROOT / 'tools/data/ioaccelerator-base-abi-26C5035r.json'
HID_ABI_JSON = ROOT / 'drivers/board/liuqin/input/hid-device-26C5035r.json'

# Mach-O / FAT / Archive / LZFSE / IM4P structural constants
MH_MAGIC_64 = 0xFEEDFACF
FAT_MAGIC = 0xCAFEBABE
CPU_TYPE_ARM64 = 0x0100000C
CPU_SUBTYPE_MASK = 0x00FFFFFF
CPU_SUBTYPE_ARM64_ALL = 0
CPU_SUBTYPE_ARM64E = 2

MH_OBJECT = 1
MH_EXECUTE = 2
MH_FILESET = 12
FILETYPE_NAMES = {
    1: 'MH_OBJECT',
    2: 'MH_EXECUTE',
    6: 'MH_DYLIB',
    8: 'MH_BUNDLE',
    11: 'MH_KEXT_BUNDLE',
    12: 'MH_FILESET',
}

LC_SEGMENT_64 = 0x19
LC_SYMTAB = 0x2
LC_DYLD_CHAINED_FIXUPS = 0x80000034
LC_FILESET_ENTRY = 0x80000035
S_ZEROFILL = 0x1
S_GB_ZEROFILL = 0xC

AR_MAGIC = b'!<arch>\n'
AR_FMAG = b'\x60\n'
LZFSE_MAGICS = (b'bvx2', b'bvx1', b'bvxn', b'bvx-')
LZFSE_EOS = b'bvx$'
LZSS_MAGIC = b'complzss'

# Default standalone layout gates (overridden from kernel/config/prelink-26C5035r.toml when present)
DEFAULT_TEXT_VMSIZE_CAP = 0x1D8000
DEFAULT_DATA_VMSIZE_CAP = 0x284000
DEFAULT_MIN_TEXT_CONST_VMA = 0xFFFFFFF007004000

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

# Verified macOS 27.3 (26C5035r) IOMobileFramebufferLegacy field offsets and methods for
# compile-only header generation when legacy-display-26C5035r.json is not supplied.
LEGACY_DISPLAY_26C5035R_DEFAULTS: dict[str, Any] = {
    'instance_size': 0x23A0,
    'display': {
        'current': 8192,
        'head': 8200,
        'tail': 8208,
        'vsync_clients': 8312,
        'surface_root': 8448,
        'default_surface': 8472,
        'width': 8624,
        'height': 8628,
        'swap_info_time': 264,
        'swap_info_held': 9114,
    },
    'request': {
        'rect0': 17,
        'rect1': 81,
        'swap_info_a': 1072,
        'swap_info_b': 1136,
        'masks': 1144,
        'options': 1156,
        'drop_reasons': 1164,
        'dims': 1168,
        'surfaces': 3336,
        'next': 4040,
        'prev': 4048,
    },
    'notify': {
        'async_reference': 24,
        'mask': 120,
        'last_time': 128,
    },
    'prototypes': [
        'bool isMainDisplay()',
        'IOReturn getDotPitch(uint32_t *)',
        'IOReturn supportedFrameInfo(uint32_t,uint32_t *,char *,uint32_t *)=0',
        'void getDisplayDimensions(uint32_t *,uint32_t *)',
        'bool startHardware()',
        'void kickSwapQueue()',
        'void completeCurrentSwap()',
        'bool validateSwap(const OriginalLegacySwapRequest *)',
        'bool getRefreshAttributes(uint64_t *,bool)',
        'IOReturn collectCompletionReports(uint32_t,void *,uint32_t *,uint32_t)=0',
        'int applyStateRequest(OriginalLegacyStateRequest *,bool)',
        'bool cancelSwapsAfterTimeout()',
        'void create_default_fb_surface()',
        'IOReturn setNotifyTagMaskGated(uint32_t,void *,uint32_t)=0',
        'IOReturn factoryPortal(void *,task_t)=0',
        'IOReturn executeFactoryConfigurations()=0',
        'IOReturn setFrameInfoNotificationState(void *,bool)=0',
        'IOReturn doSwapInfoNotify(void *,const void *)=0',
        'IOReturn notifyCrcReady(uint32_t)=0',
        'IOReturn setDisplayDevice(uint32_t)',
        'IOReturn setDigitalOutMode(uint32_t,uint32_t)',
        'IOReturn setGammaTable(void *)',
        'IOReturn setColorRemapMode(uint32_t)',
        'IOReturn getColorRemapMode(uint32_t *)',
        'IOReturn swapSetColorMatrix(void *,uint32_t,uint32_t)',
        'bool finfoSupportIOSharedQueue()',
        'uint64_t protectionBits()',
    ],
}

# VerifiedBlockPolicy.h (16-byte ABI matching UniXNU/VirtioMmioBlock & UniXNU/ShengUfs)
VERIFIED_BLOCK_POLICY_H = '''// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef NATIVE_VERIFIED_BLOCK_POLICY_H
#define NATIVE_VERIFIED_BLOCK_POLICY_H
#include <stdint.h>
struct NativeVerifiedBlockPolicy {
  const uint8_t *manifest;
  uint64_t manifestBytes;
};
static_assert(sizeof(NativeVerifiedBlockPolicy) == 16 && alignof(NativeVerifiedBlockPolicy) == 8);
extern "C" {
#if defined(NATIVE_VERIFIED_POLICY_HANDOFF) && NATIVE_VERIFIED_POLICY_HANDOFF
extern NativeVerifiedBlockPolicy verified_root_policies[];
extern uint64_t verified_root_policy_count;
#else
extern const NativeVerifiedBlockPolicy verified_root_policies[];
extern const uint64_t verified_root_policy_count;
#endif
}
#endif
'''


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open('rb') as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b''):
            digest.update(chunk)
    return digest.hexdigest()


def load_toml(path: Path) -> dict[str, Any]:
    return tomllib.loads(path.read_text(encoding='utf-8'))


def load_layout_gates() -> dict[str, int]:
    gates = {
        'text_vmsize_cap': DEFAULT_TEXT_VMSIZE_CAP,
        'data_vmsize_cap': DEFAULT_DATA_VMSIZE_CAP,
        'min_text_const_vma': DEFAULT_MIN_TEXT_CONST_VMA,
    }
    if PRELINK_CONFIG.is_file():
        cfg = load_toml(PRELINK_CONFIG).get('layout_gates', {})
        for key in gates:
            if key in cfg:
                gates[key] = int(cfg[key])
    return gates


def run_cmd(
    cmd: list[str | Path],
    *,
    cwd: Path | None = None,
    env: dict[str, str] | None = None,
) -> None:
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
    run_cmd(['git', 'init', '-q', dest])
    if sparse_paths:
        run_cmd(['git', '-C', dest, 'sparse-checkout', 'set', '--no-cone', *sparse_paths])
        run_cmd(['git', '-C', dest, 'fetch', '-q', '--depth', '1', '--filter=blob:none', url, commit])
    else:
        run_cmd(['git', '-C', dest, 'fetch', '-q', '--depth', '1', url, commit])
    run_cmd(['git', '-C', dest, 'checkout', '-q', '--force', 'FETCH_HEAD'])


def apply_patch_idempotent(repo_dir: Path, patch_path: Path) -> str:
    """Apply a git diff patch cleanly if not already applied; returns 'applied' or 'already_applied'."""
    if not patch_path.is_file():
        raise FileNotFoundError(f'Missing patch file: {patch_path}')
    rev = subprocess.run(
        ['git', '-C', str(repo_dir), 'apply', '--reverse', '--check', str(patch_path)],
        capture_output=True,
        text=True,
    )
    if rev.returncode == 0:
        return 'already_applied'
    run_cmd(['git', '-C', repo_dir, 'apply', '--check', patch_path])
    run_cmd(['git', '-C', repo_dir, 'apply', patch_path])
    return 'applied'


# ---------------------------------------------------------------------------
# Pure-Python ASN.1 DER / IM4P / LZFSE / FAT / Archive / Mach-O 64 validator
# ---------------------------------------------------------------------------

def _encode_der_length(length: int) -> bytes:
    if length < 0:
        raise ValueError('Negative DER length')
    if length < 0x80:
        return bytes([length])
    raw = length.to_bytes((length.bit_length() + 7) // 8, 'big')
    return bytes([0x80 | len(raw)]) + raw


def _encode_der_tlv(tag: int, body: bytes) -> bytes:
    return bytes([tag]) + _encode_der_length(len(body)) + body


def encode_im4p(payload: bytes, fourcc: str = 'krnl', description: str = 'UniXNU-liuqin-26C5035r') -> bytes:
    """Encode an Apple IM4P ASN.1 DER container wrapping raw or LZFSE payload bytes."""
    if len(fourcc) != 4 or not fourcc.isascii():
        raise ValueError(f'IM4P fourcc must be 4 ASCII chars, got {fourcc!r}')
    if not description.isascii():
        raise ValueError(f'IM4P description must be ASCII, got {description!r}')
    body = (
        _encode_der_tlv(0x16, b'IM4P')
        + _encode_der_tlv(0x16, fourcc.encode('ascii'))
        + _encode_der_tlv(0x16, description.encode('ascii'))
        + _encode_der_tlv(0x04, payload)
    )
    return _encode_der_tlv(0x30, body)


def _parse_der_tlv(data: bytes, offset: int, limit: int) -> tuple[int, int, int, int]:
    """Parse one ASN.1 DER TLV within data[offset:limit]; returns (tag, body_start, body_end, next_offset)."""
    if offset + 2 > limit:
        raise ValueError(f'DER TLV truncated at offset {offset}')
    tag = data[offset]
    first_len = data[offset + 1]
    pos = offset + 2
    if first_len == 0x80:
        raise ValueError(f'Indefinite DER length unsupported at offset {offset}')
    if first_len & 0x80:
        count = first_len & 0x7F
        if count == 0 or count > 8 or pos + count > limit:
            raise ValueError(f'Malformed DER long length ({count} bytes) at offset {offset}')
        length = int.from_bytes(data[pos:pos + count], 'big')
        if length < 0x80 or data[pos] == 0:
            raise ValueError(f'Non-canonical DER length at offset {offset}')
        pos += count
    else:
        length = first_len
    body_end = pos + length
    if body_end > limit:
        raise ValueError(f'DER element length {length} exceeds container bound {limit} at offset {offset}')
    return tag, pos, body_end, body_end


def extract_im4p_payload(data: bytes) -> tuple[str, str, bytes]:
    """Parse an IM4P DER blob and return (fourcc, description, payload_bytes)."""
    tag, start, end, next_off = _parse_der_tlv(data, 0, len(data))
    if tag != 0x30 or next_off != len(data):
        raise ValueError('IM4P must be a single outer ASN.1 DER SEQUENCE covering the entire file')
    items: list[tuple[int, bytes]] = []
    pos = start
    while pos < end:
        item_tag, body_start, body_end, pos = _parse_der_tlv(data, pos, end)
        items.append((item_tag, data[body_start:body_end]))
    if len(items) < 4:
        raise ValueError(f'IM4P SEQUENCE requires at least 4 elements, found {len(items)}')
    if items[0] != (0x16, b'IM4P'):
        raise ValueError(f'IM4P element 0 must be IA5String "IM4P", got tag={items[0][0]:#x} val={items[0][1]!r}')
    if items[1][0] != 0x16 or len(items[1][1]) != 4:
        raise ValueError('IM4P element 1 must be a 4-byte IA5String fourcc')
    if items[2][0] != 0x16:
        raise ValueError('IM4P element 2 must be an IA5String description')
    if items[3][0] != 0x04 or not items[3][1]:
        raise ValueError('IM4P element 3 must be a non-empty OCTET STRING payload')
    return items[1][1].decode('ascii'), items[2][1].decode('ascii', errors='replace'), items[3][1]


def verify_lzfse_bytes(data: bytes) -> dict[str, Any]:
    errors: list[str] = []
    magic = data[:4].decode('ascii', errors='replace') if len(data) >= 4 else ''
    if len(data) < 8:
        errors.append(f'LZFSE stream too short ({len(data)} bytes < 8)')
    elif data[:4] not in LZFSE_MAGICS:
        errors.append(f'Invalid LZFSE block magic {data[:4]!r} (expected one of {LZFSE_MAGICS})')
    has_eos = len(data) >= 8 and data.endswith(LZFSE_EOS)
    if not has_eos:
        errors.append('LZFSE stream missing trailing bvx$ end-of-stream marker')
    return {
        'ok': not errors,
        'format': 'lzfse',
        'bytes': len(data),
        'magic': magic,
        'has_eos_marker': has_eos,
        'errors': errors,
    }


def verify_macho64_bytes(
    data: bytes,
    *,
    require_arm64e: bool = True,
    check_data_budget: bool = True,
    text_vmsize_cap: int | None = None,
    data_vmsize_cap: int | None = None,
    min_text_const_vma: int | None = None,
) -> dict[str, Any]:
    gates = load_layout_gates()
    text_cap = gates['text_vmsize_cap'] if text_vmsize_cap is None else text_vmsize_cap
    data_cap = gates['data_vmsize_cap'] if data_vmsize_cap is None else data_vmsize_cap
    min_tc_vma = gates['min_text_const_vma'] if min_text_const_vma is None else min_text_const_vma

    errors: list[str] = []
    warnings: list[str] = []
    if len(data) < 32:
        return {
            'ok': False,
            'format': 'macho64',
            'bytes': len(data),
            'errors': [f'Truncated Mach-O 64-bit header ({len(data)} bytes < 32)'],
            'warnings': [],
        }

    magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, _reserved = struct.unpack_from('<8I', data, 0)
    if magic != MH_MAGIC_64:
        errors.append(f'Bad Mach-O magic {magic:#010x} (expected MH_MAGIC_64 {MH_MAGIC_64:#010x})')
    if cputype != CPU_TYPE_ARM64:
        errors.append(f'Bad cputype {cputype:#010x} (expected CPU_TYPE_ARM64 {CPU_TYPE_ARM64:#010x})')
    base_subtype = cpusubtype & CPU_SUBTYPE_MASK
    if require_arm64e and base_subtype != CPU_SUBTYPE_ARM64E:
        errors.append(
            f'Bad cpusubtype {cpusubtype:#010x} (base={base_subtype}, expected CPU_SUBTYPE_ARM64E={CPU_SUBTYPE_ARM64E})'
        )
    if 32 + sizeofcmds > len(data):
        errors.append(f'Load commands overrun file: 32 + {sizeofcmds} > {len(data)}')

    segments: list[dict[str, Any]] = []
    fileset_entries: list[dict[str, Any]] = []
    has_chained_fixups = False
    has_symtab = False
    offset = 32
    cmd_limit = min(len(data), 32 + sizeofcmds)

    for idx in range(ncmds):
        if offset + 8 > cmd_limit:
            errors.append(f'Load command #{idx} truncated at offset {offset}')
            break
        cmd, cmdsize = struct.unpack_from('<2I', data, offset)
        if cmdsize < 8 or (cmdsize % 4) != 0:
            errors.append(f'Load command #{idx} ({cmd:#x}) has invalid size {cmdsize}')
            break
        if offset + cmdsize > cmd_limit:
            errors.append(f'Load command #{idx} ({cmd:#x}) extends past sizeofcmds ({offset + cmdsize} > {cmd_limit})')
            break

        if cmd == LC_SEGMENT_64:
            if cmdsize < 72:
                errors.append(f'LC_SEGMENT_64 #{idx} too short ({cmdsize} < 72)')
            else:
                seg_raw, vmaddr, vmsize, fileoff, filesize, maxprot, initprot, nsects, segflags = struct.unpack_from(
                    '<16s4Q4I', data, offset + 8
                )
                segname = seg_raw.split(b'\0', 1)[0].decode('ascii', errors='replace')
                expected_size = 72 + 80 * nsects
                if cmdsize != expected_size:
                    errors.append(
                        f'Segment {segname!r} cmdsize {cmdsize} != 72 + 80*{nsects} ({expected_size})'
                    )
                if filesize and (fileoff + filesize > len(data)):
                    errors.append(
                        f'Segment {segname!r} file range [{fileoff:#x}, {fileoff + filesize:#x}) exceeds file size {len(data):#x}'
                    )
                if vmsize and filesize > vmsize:
                    errors.append(f'Segment {segname!r} filesize {filesize:#x} > vmsize {vmsize:#x}')
                if filetype in (MH_EXECUTE, MH_FILESET) and vmsize:
                    if (vmaddr & 0xFFF) != 0:
                        errors.append(f'Segment {segname!r} vmaddr {vmaddr:#x} not 4 KiB page-aligned')
                    if (vmsize & 0xFFF) != 0:
                        errors.append(f'Segment {segname!r} vmsize {vmsize:#x} not 4 KiB page-aligned')
                    if filesize and (fileoff & 0xFFF) != 0:
                        errors.append(f'Segment {segname!r} fileoff {fileoff:#x} not 4 KiB page-aligned')

                sections: list[dict[str, Any]] = []
                for sidx in range(nsects):
                    sat = offset + 72 + sidx * 80
                    if sat + 80 > offset + cmdsize:
                        errors.append(f'Segment {segname!r} section #{sidx} truncated')
                        break
                    s_name_b, s_seg_b, s_addr, s_size, s_off, s_align, s_reloff, s_nreloc, s_flags = struct.unpack_from(
                        '<16s16s2Q5I', data, sat
                    )
                    s_name = s_name_b.split(b'\0', 1)[0].decode('ascii', errors='replace')
                    s_seg = s_seg_b.split(b'\0', 1)[0].decode('ascii', errors='replace')
                    if s_align > 20:
                        errors.append(f'Section {s_seg},{s_name} alignment 2^{s_align} exceeds sanity cap 2^20')
                    sec_type = s_flags & 0xFF
                    if s_size and sec_type not in (S_ZEROFILL, S_GB_ZEROFILL):
                        if s_off + s_size > len(data):
                            errors.append(
                                f'Section {s_seg},{s_name} file range [{s_off:#x}, {s_off + s_size:#x}) exceeds file size {len(data):#x}'
                            )
                    if filetype in (MH_EXECUTE, MH_FILESET) and s_size and s_align:
                        align_bytes = 1 << s_align
                        if (s_addr % align_bytes) != 0:
                            errors.append(
                                f'Section {s_seg},{s_name} addr {s_addr:#x} misaligned to 2^{s_align} ({align_bytes:#x})'
                            )
                    if vmsize and s_size and (s_addr < vmaddr or s_addr + s_size > vmaddr + vmsize):
                        errors.append(
                            f'Section {s_seg},{s_name} [{s_addr:#x}, {s_addr + s_size:#x}) outside segment '
                            f'{segname} [{vmaddr:#x}, {vmaddr + vmsize:#x})'
                        )
                    sections.append({
                        'name': s_name,
                        'segment': s_seg,
                        'addr': hex(s_addr),
                        'size': s_size,
                        'offset': s_off,
                        'align': s_align,
                    })

                segments.append({
                    'name': segname,
                    'vmaddr': hex(vmaddr),
                    'vmaddr_int': vmaddr,
                    'vmsize': vmsize,
                    'fileoff': fileoff,
                    'filesize': filesize,
                    'maxprot': maxprot,
                    'initprot': initprot,
                    'sections': sections,
                })
        elif cmd == LC_FILESET_ENTRY:
            if cmdsize < 32:
                errors.append(f'LC_FILESET_ENTRY #{idx} too short ({cmdsize} < 32)')
            else:
                e_vmaddr, e_fileoff, e_id_off, _ = struct.unpack_from('<2Q2I', data, offset + 8)
                if e_id_off < cmdsize:
                    raw_id = data[offset + e_id_off:offset + cmdsize].split(b'\0', 1)[0]
                    entry_id = raw_id.decode('ascii', errors='replace')
                else:
                    entry_id = ''
                    errors.append(f'LC_FILESET_ENTRY #{idx} entry_id offset {e_id_off} out of bounds')
                entry_info: dict[str, Any] = {
                    'entry_id': entry_id,
                    'vmaddr': hex(e_vmaddr),
                    'fileoff': e_fileoff,
                }
                if e_fileoff + 32 > len(data):
                    errors.append(f'Fileset entry {entry_id!r} fileoff {e_fileoff:#x} exceeds file size {len(data):#x}')
                else:
                    emagic, _ecpu, esubtype = struct.unpack_from('<3I', data, e_fileoff)
                    entry_info['magic'] = hex(emagic)
                    entry_info['cpusubtype'] = hex(esubtype)
                    if emagic != MH_MAGIC_64:
                        errors.append(f'Fileset entry {entry_id!r} has bad Mach-O magic {emagic:#010x}')
                    if entry_id == 'com.apple.kernel' and esubtype != cpusubtype:
                        errors.append(
                            f'com.apple.kernel cpusubtype {esubtype:#010x} != fileset root cpusubtype {cpusubtype:#010x} '
                            '(DarwinBoot requires exact capability-bit parity)'
                        )
                fileset_entries.append(entry_info)
        elif cmd == LC_DYLD_CHAINED_FIXUPS:
            has_chained_fixups = True
        elif cmd == LC_SYMTAB:
            has_symtab = True

        offset += cmdsize

    if not errors and offset != 32 + sizeofcmds:
        errors.append(f'Load commands consumed {offset - 32} bytes, header declares sizeofcmds={sizeofcmds}')
    if not errors and filetype in (MH_EXECUTE, MH_FILESET) and not segments:
        errors.append(f'{FILETYPE_NAMES.get(filetype, filetype)} contains zero LC_SEGMENT_64 commands')
    if not errors and filetype == MH_FILESET and not fileset_entries:
        errors.append('MH_FILESET contains zero LC_FILESET_ENTRY commands')

    # Standalone kernel __TEXT / __DATA / __TEXT_CONST budget gates
    layout_gates_report: dict[str, Any] = {}
    if check_data_budget and filetype == MH_EXECUTE:
        by_name = {s['name']: s for s in segments}
        if '__TEXT' in by_name:
            tv = by_name['__TEXT']['vmsize']
            text_ok = tv <= text_cap
            layout_gates_report['text_vmsize'] = tv
            layout_gates_report['text_vmsize_hex'] = hex(tv)
            layout_gates_report['text_vmsize_cap'] = hex(text_cap)
            layout_gates_report['text_slack_bytes'] = text_cap - tv
            layout_gates_report['text_ok'] = text_ok
            if not text_ok:
                errors.append(f'Standalone __TEXT vmsize {tv:#x} exceeds cap {text_cap:#x}')
        if '__DATA' in by_name:
            dv = by_name['__DATA']['vmsize']
            # Standalone __DATA must remain strictly below 0x284000 (verified liuqin baseline: 0x280000)
            data_ok = dv < data_cap
            layout_gates_report['data_vmsize'] = dv
            layout_gates_report['data_vmsize_hex'] = hex(dv)
            layout_gates_report['data_vmsize_cap'] = hex(data_cap)
            layout_gates_report['data_slack_bytes'] = data_cap - dv
            layout_gates_report['data_ok'] = data_ok
            if not data_ok:
                errors.append(f'Standalone __DATA vmsize {dv:#x} exceeds budget (< {data_cap:#x})')
        if '__TEXT_CONST' in by_name:
            tc_va = by_name['__TEXT_CONST']['vmaddr_int']
            tc_ok = tc_va >= min_tc_vma
            layout_gates_report['text_const_vma'] = hex(tc_va)
            layout_gates_report['min_text_const_vma'] = hex(min_tc_vma)
            layout_gates_report['text_const_ok'] = tc_ok
            if not tc_ok:
                errors.append(f'Standalone __TEXT_CONST VMA {tc_va:#x} below minimum {min_tc_vma:#x}')

    public_segments = [{k: v for k, v in s.items() if k != 'vmaddr_int'} for s in segments]
    return {
        'ok': not errors,
        'format': 'macho64',
        'bytes': len(data),
        'magic': hex(magic),
        'cputype': hex(cputype),
        'cpusubtype': hex(cpusubtype),
        'arm64e': cputype == CPU_TYPE_ARM64 and base_subtype == CPU_SUBTYPE_ARM64E,
        'filetype': FILETYPE_NAMES.get(filetype, f'unknown({filetype})'),
        'filetype_int': filetype,
        'ncmds': ncmds,
        'sizeofcmds': sizeofcmds,
        'flags': hex(flags),
        'has_chained_fixups': has_chained_fixups,
        'has_symtab': has_symtab,
        'segments': public_segments,
        'fileset_entries_count': len(fileset_entries),
        'fileset_entries': fileset_entries[:16],
        'layout_gates': layout_gates_report,
        'errors': errors,
        'warnings': warnings,
    }


def verify_archive_bytes(data: bytes, *, require_arm64e: bool = True) -> dict[str, Any]:
    errors: list[str] = []
    if not data.startswith(AR_MAGIC):
        return {
            'ok': False,
            'format': 'archive',
            'bytes': len(data),
            'members': [],
            'errors': ['Missing BSD static archive magic !<arch>\\n'],
        }

    offset = len(AR_MAGIC)
    members: list[dict[str, Any]] = []
    symtab_members: list[str] = []

    while offset < len(data):
        if offset + 60 > len(data):
            errors.append(f'Truncated archive member header at offset {offset}')
            break
        hdr = data[offset:offset + 60]
        if hdr[58:60] != AR_FMAG:
            errors.append(f'Invalid archive member trailer {hdr[58:60]!r} at offset {offset}')
            break
        raw_name = hdr[0:16].decode('ascii', errors='replace').rstrip(' ')
        size_str = hdr[48:58].decode('ascii', errors='replace').strip()
        try:
            size = int(size_str)
        except ValueError:
            errors.append(f'Invalid archive member size {size_str!r} at offset {offset}')
            break
        payload_start = offset + 60
        payload_end = payload_start + size
        if payload_end > len(data):
            errors.append(f'Archive member {raw_name!r} payload overrun ({payload_end} > {len(data)})')
            break

        payload = data[payload_start:payload_end]
        if raw_name.startswith('#1/'):
            try:
                ext_len = int(raw_name[3:])
            except ValueError:
                errors.append(f'Invalid BSD extended name {raw_name!r} at offset {offset}')
                break
            if ext_len > len(payload):
                errors.append(f'BSD extended name length {ext_len} exceeds member payload {len(payload)}')
                break
            name = payload[:ext_len].split(b'\0', 1)[0].decode('utf-8', errors='replace')
            body = payload[ext_len:]
        else:
            name = raw_name.rstrip('/')
            body = payload

        if name in ('__.SYMDEF', '__.SYMDEF SORTED', '__.SYMDEF_64', '', '/'):
            symtab_members.append(name or raw_name)
        else:
            res = verify_macho64_bytes(body, require_arm64e=require_arm64e, check_data_budget=False)
            if res['ok'] and res.get('filetype_int') != MH_OBJECT:
                res['ok'] = False
                res['errors'].append(f'Archive member {name!r} filetype is {res.get("filetype")}, expected MH_OBJECT')
            if not res['ok']:
                for err in res['errors']:
                    errors.append(f'Member {name!r}: {err}')
            members.append({
                'name': name,
                'bytes': len(body),
                'ok': res['ok'],
                'arm64e': res.get('arm64e', False),
                'cpusubtype': res.get('cpusubtype'),
                'filetype': res.get('filetype'),
            })

        offset = payload_end + (size & 1)

    if not members:
        errors.append('Static archive contains zero Mach-O object members')

    return {
        'ok': not errors,
        'format': 'archive',
        'bytes': len(data),
        'member_count': len(members),
        'symtab_members': symtab_members,
        'members': members,
        'errors': errors,
    }


def verify_fat_macho_bytes(data: bytes, *, require_arm64e: bool = True) -> dict[str, Any]:
    errors: list[str] = []
    if len(data) < 8:
        return {'ok': False, 'format': 'fat_macho', 'bytes': len(data), 'errors': ['Truncated FAT header']}
    magic, nfat = struct.unpack_from('>2I', data, 0)
    if magic != FAT_MAGIC:
        return {'ok': False, 'format': 'fat_macho', 'bytes': len(data), 'errors': [f'Bad FAT magic {magic:#x}']}
    if nfat == 0 or 8 + 20 * nfat > len(data):
        return {'ok': False, 'format': 'fat_macho', 'bytes': len(data), 'errors': [f'Invalid FAT slice count {nfat}']}
    slices: list[dict[str, Any]] = []
    arm64_found = False
    for i in range(nfat):
        cpu, sub, off, sz, align_pow = struct.unpack_from('>5I', data, 8 + 20 * i)
        if off + sz > len(data):
            errors.append(f'FAT slice #{i} [{off:#x}, {off + sz:#x}) exceeds file size {len(data):#x}')
            continue
        inner = verify_macho64_bytes(
            data[off:off + sz],
            require_arm64e=(require_arm64e and cpu == CPU_TYPE_ARM64),
            check_data_budget=False,
        )
        if cpu == CPU_TYPE_ARM64:
            arm64_found = True
        if not inner['ok']:
            errors.extend(f'FAT slice #{i}: {e}' for e in inner['errors'])
        slices.append({
            'cputype': hex(cpu),
            'cpusubtype': hex(sub),
            'offset': off,
            'size': sz,
            'align': align_pow,
            'ok': inner['ok'],
        })
    if not arm64_found:
        errors.append('FAT binary contains no CPU_TYPE_ARM64 slice')
    return {
        'ok': not errors,
        'format': 'fat_macho',
        'bytes': len(data),
        'slices': slices,
        'errors': errors,
    }


def verify_im4p_bytes(data: bytes, *, require_arm64e: bool = True) -> dict[str, Any]:
    errors: list[str] = []
    try:
        fourcc, description, payload = extract_im4p_payload(data)
    except ValueError as exc:
        return {
            'ok': False,
            'format': 'im4p',
            'bytes': len(data),
            'errors': [str(exc)],
        }

    payload_report: dict[str, Any]
    if payload[:4] in LZFSE_MAGICS:
        payload_report = verify_lzfse_bytes(payload)
    elif payload[:4] == b'\xcf\xfa\xed\xfe':
        payload_report = verify_macho64_bytes(payload, require_arm64e=require_arm64e, check_data_budget=False)
    elif payload[:4] == b'\xca\xfe\xba\xbe':
        payload_report = verify_fat_macho_bytes(payload, require_arm64e=require_arm64e)
    elif payload.startswith(LZSS_MAGIC):
        payload_report = {'ok': True, 'format': 'lzss', 'bytes': len(payload), 'errors': []}
    else:
        payload_report = {
            'ok': False,
            'format': 'unknown',
            'bytes': len(payload),
            'errors': [f'Unrecognized IM4P payload prefix {payload[:8]!r}'],
        }

    if not payload_report['ok']:
        errors.extend(f'IM4P payload: {e}' for e in payload_report.get('errors', []))

    return {
        'ok': not errors,
        'format': 'im4p',
        'bytes': len(data),
        'fourcc': fourcc,
        'description': description,
        'payload_bytes': len(payload),
        'payload_sha256': sha256_bytes(payload),
        'payload': payload_report,
        'errors': errors,
    }


def verify_macho_bytes(
    data: bytes,
    *,
    require_arm64e: bool = True,
    check_data_budget: bool = True,
) -> dict[str, Any]:
    """Auto-detect and validate Mach-O 64-bit, BSD archive, FAT Mach-O, IM4P, or LZFSE bytes."""
    if len(data) < 4:
        return {
            'ok': False,
            'format': 'unknown',
            'bytes': len(data),
            'errors': [f'File too short ({len(data)} bytes)'],
        }
    if data[:4] == b'\xcf\xfa\xed\xfe':
        return verify_macho64_bytes(
            data,
            require_arm64e=require_arm64e,
            check_data_budget=check_data_budget,
        )
    if data.startswith(AR_MAGIC):
        return verify_archive_bytes(data, require_arm64e=require_arm64e)
    if data[:4] == b'\xca\xfe\xba\xbe':
        return verify_fat_macho_bytes(data, require_arm64e=require_arm64e)
    if data[0] == 0x30:
        return verify_im4p_bytes(data, require_arm64e=require_arm64e)
    if data[:4] in LZFSE_MAGICS:
        return verify_lzfse_bytes(data)
    return {
        'ok': False,
        'format': 'unknown',
        'bytes': len(data),
        'errors': [f'Unrecognized binary format magic {data[:8]!r}'],
    }


def verify_macho_path(
    path: Path,
    *,
    require_arm64e: bool = True,
    check_data_budget: bool = True,
) -> dict[str, Any]:
    if not path.is_file():
        return {
            'ok': False,
            'file': str(path),
            'format': 'missing',
            'errors': [f'File not found: {path}'],
        }
    data = path.read_bytes()
    result = verify_macho_bytes(data, require_arm64e=require_arm64e, check_data_budget=check_data_budget)
    result['file'] = str(path)
    result['sha256'] = sha256_bytes(data)
    return result


# ---------------------------------------------------------------------------
# Subcommand 1: inventory & cross-archive symbol contract audit
# ---------------------------------------------------------------------------

UPSTREAM_ROLES: dict[str, dict[str, Any]] = {
    'ArmCpu': {
        'role': 'kernel-archive',
        'archive': 'libArmCpu.a',
        'sources': ['ArmCpu.cpp'],
        'defines': [],
        'notes': 'GICv3 SMP & Group-1 SGI/SPI interrupt provider; patched with ArmCpu.patch for SM8475 SMP & liuqin_fb_mark',
    },
    'ArmDTPlatform': {
        'role': 'kernel-archive',
        'archive': 'libArmDTPlatform.a',
        'sources': ['ArmDTPlatform.cpp'],
        'defines': [],
        'notes': 'Generic DeviceTree IODTPlatformExpert',
    },
    'DarwinBoot': {
        'role': 'uefi-loader',
        'archive': None,
        'sources': ['DarwinBootPkg/Driver/DarwinBoot.c', 'DarwinBootPkg/Driver/Entry.S'],
        'defines': [],
        'notes': 'EDK II CLANGPDB AARCH64 UEFI DXE loader (built by tools/build-support/uefi.py, not -mkernel)',
    },
    'SoftwareAES': {
        'role': 'kernel-archive',
        'archive': 'libSoftwareAES.a',
        'sources': ['NativeAES.cpp'],
        'extra_repo_sources': ['tools/data/native-aes-original-bindings.S'],
        'defines': ['-DNATIVE_AES_DARWIN26=1'],
        'notes': 'Software IOAESAccelerator with Darwin 26/26C5035r PAC discriminator and 22 original N_ABS bindings',
    },
    'Adreno740': {
        'role': 'embedded-headers',
        'archive': 'libLiuqinGpu.a',
        'sources': [],
        'defines': [],
        'notes': 'Header dependency for SM8475 Adreno 730 GPU bring-up in libLiuqinGpu.a',
    },
    'AdrenoMetal': {
        'role': 'userspace-metal',
        'archive': None,
        'sources': ['IOGPUMetalDeviceShim.h'],
        'defines': [],
        'notes': 'Userspace ObjC++ Metal shim patched with AdrenoMetal.patch for macOS 27.3 26C5035r selectors',
    },
    'GopFramebuffer': {
        'role': 'kernel-archive',
        'archive': 'libGopFramebuffer.a',
        'sources': ['NativeGOPPresenter.cpp'],
        'defines': [],
        'notes': 'GOP presenter & shared headers for libLiuqinDisplay.a (NativeLegacyDisplay.cpp)',
    },
    'QcomGeniSpi': {
        'role': 'embedded-source',
        'archive': 'libLiuqinInput.a',
        'sources': ['GeniSpi.c'],
        'defines': [],
        'notes': 'Compiled directly into libLiuqinInput.a by xnu_compile.py',
    },
    'AppleKeyStoreState': {
        'role': 'kernel-archive',
        'archive': 'libAppleKeyStoreState.a',
        'sources': ['NativeKeyStoreEvents.cpp'],
        'defines': [],
        'notes': 'AppleKeyStore state & selector provider for aks=1',
    },
    'RamBlock': {
        'role': 'kernel-archive',
        'archive': 'libRamBlock.a',
        'sources': ['NativeRamBlock.cpp'],
        'defines': [],
        'notes': 'RAM-backed & persistent-overlay IOBlockStorageDevice; requires IOStorageFamily + TARGET_OS_OSX=1 shim',
    },
    'ShengNovatekTouch': {
        'role': 'embedded-source',
        'archive': 'libLiuqinInput.a',
        'sources': ['NvtProtocol.c'],
        'defines': [],
        'notes': 'Compiled directly into libLiuqinInput.a by xnu_compile.py',
    },
    'ShengUfs': {
        'role': 'kernel-archive',
        'archive': 'libLiuqinStorage.a',
        'sources': ['NativeUfs.cpp'],
        'defines': [
            '-DNATIVE_UFS_SOURCE_API=1',
            '-DNATIVE_VERIFIED_BLOCK=1',
            '-DNATIVE_VERIFIED_BLOCK_MULTI_POLICY=1',
            '-DNATIVE_VERIFIED_POLICY_HANDOFF=1',
            '-mgeneral-regs-only',
        ],
        'notes': 'UFS root storage driver; requires IOStorageFamily + TARGET_OS_OSX=1 shim + VerifiedRoot + VerifiedBlockPolicy.h',
    },
    'QcaBluetooth': {
        'role': 'embedded-headers',
        'archive': 'libLiuqinWirelessBoard.a',
        'sources': [],
        'defines': [],
        'notes': 'Header dependency for WCN6855 Bluetooth UART20 in libLiuqinWirelessBoard.a',
    },
    'Ath12kWifi': {
        'role': 'embedded-headers',
        'archive': 'libLiuqinWirelessBoard.a',
        'sources': [],
        'defines': [],
        'notes': 'Header dependency for WCN6855 Wi-Fi PCIe0 in libLiuqinWirelessBoard.a',
    },
    'AdrenoFirmware': {
        'role': 'embedded-headers',
        'archive': 'libLiuqinGpu.a',
        'sources': [],
        'defines': [],
        'notes': 'Adreno HFI / firmware header kit used by libLiuqinGpu.a',
    },
    'AdrenoPM4': {
        'role': 'embedded-headers',
        'archive': 'libLiuqinGpu.a',
        'sources': [],
        'defines': [],
        'notes': 'Adreno PM4 command packet header kit used by libLiuqinGpu.a',
    },
    'AirNir': {
        'role': 'userspace-compiler',
        'archive': None,
        'sources': [],
        'defines': [],
        'notes': 'AIR-to-NIR shader translation kit for userspace Metal/Turnip compiler',
    },
    'ArmSmmu4K': {
        'role': 'embedded-headers',
        'archive': 'libLiuqinGpu.a',
        'sources': [],
        'defines': [],
        'notes': 'ARM SMMU-500 4 KiB translation kit used by libLiuqinGpu.a',
    },
    'XnuPrelink': {
        'role': 'prelink-tool',
        'archive': None,
        'sources': ['emit_prelink.py', 'fileset_emit.py', 'fileset_layout.py', 'fileset_segmented.py'],
        'defines': [],
        'notes': 'MH_FILESET prelinker; patched with XnuPrelink.patch for cpusubtype parity, N_ABS branches, and corecrypto HMAC',
    },
    'VerifiedRoot': {
        'role': 'kernel-archive',
        'archive': 'libLiuqinStorage.a',
        'sources': ['src/verified_root.c', 'adapters/xnu_crypto.c'],
        'defines': [],
        'notes': 'Authenticated block read verifier compiled with C bsd_init recipe into libLiuqinStorage.a',
    },
    'Sm8550Common': {
        'role': 'embedded-headers',
        'archive': 'libLiuqinGpu.a',
        'sources': [],
        'defines': [],
        'notes': 'Qualcomm SM8550/SM8475 GPU platform headers used by libLiuqinGpu.a',
    },
    'linux_liuqin': {
        'role': 'reference',
        'archive': None,
        'sources': [],
        'defines': [],
        'notes': 'Linux SM8450/SM8475 Xiaomi Pad 6 Pro hardware reference tree (not compiled)',
    },
}


def _scan_files_for_symbol(rel_paths: list[str], pattern: str) -> list[dict[str, Any]]:
    rx = re.compile(pattern)
    hits: list[dict[str, Any]] = []
    for rel in rel_paths:
        p = ROOT / rel
        if not p.is_file():
            continue
        for lineno, line in enumerate(p.read_text(encoding='utf-8', errors='replace').splitlines(), start=1):
            if rx.search(line):
                hits.append({'file': rel, 'line': lineno, 'text': line.strip()[:140]})
    return hits


def audit_symbol_contracts() -> dict[str, Any]:
    """Audit cross-archive and kernel/board symbol contracts directly against repository sources."""
    contracts_spec: list[dict[str, Any]] = [
        {
            'symbol': 'native_owner_root_accepted',
            'category': 'kernel-verified-root',
            'provider_files': [
                'kernel/patches/xnu-12377.121.6/base/offline-owner-root-binding-audit.patch',
                'tools/build-support/xnu_compile.py',
            ],
            'provider_pattern': r'volatile\s+int\s+native_owner_root_accepted\s*=',
            'consumer_files': [
                'kernel/patches/xnu-12377.121.6/macos/macos-owner-root-authenticated-open.patch',
                'kernel/patches/xnu-12377.121.6/base/offline-owner-root-binding-audit.patch',
            ],
            'consumer_pattern': r'extern\s+volatile\s+int\s+native_owner_root_accepted',
            'linkage': 'strong-in-xnu-patch / weak-bootstrap-stub',
        },
        {
            'symbol': 'native_owner_root_mount_device',
            'category': 'kernel-verified-root',
            'provider_files': [
                'kernel/patches/xnu-12377.121.6/base/offline-owner-root-binding-audit.patch',
                'tools/build-support/xnu_compile.py',
            ],
            'provider_pattern': r'volatile\s+dev_t\s+native_owner_root_mount_device\s*=',
            'consumer_files': [
                'kernel/patches/xnu-12377.121.6/macos/macos-owner-root-authenticated-open.patch',
                'kernel/patches/xnu-12377.121.6/base/offline-owner-root-binding-audit.patch',
            ],
            'consumer_pattern': r'extern\s+volatile\s+dev_t\s+native_owner_root_mount_device',
            'linkage': 'strong-in-xnu-patch / weak-bootstrap-stub',
        },
        {
            'symbol': 'native_exit_trace',
            'category': 'kernel-diagnostics',
            'provider_files': ['tools/build-support/xnu_compile.py'],
            'provider_pattern': r'void\s+native_exit_trace\s*\(',
            'consumer_files': ['kernel/patches/xnu-12377.121.6/macos/macos-droidvm-k27-parity.patch'],
            'consumer_pattern': r'extern\s+void\s+native_exit_trace\s*\(.*weak_import',
            'linkage': 'weak_import / weak-bootstrap-stub',
        },
        {
            'symbol': 'sheng_keyboard_cover_allocate',
            'category': 'input',
            'provider_files': ['drivers/board/liuqin/input/KeyboardCover.cpp'],
            'provider_pattern': r'extern\s+"C"\s+IOService\s*\*\s*sheng_keyboard_cover_allocate\s*\(\s*void\s*\)\s*\{',
            'consumer_files': ['drivers/board/liuqin/input/LiuqinKeyboard.cpp'],
            'consumer_pattern': r'sheng_keyboard_cover_allocate\s*\(',
            'linkage': 'strong (libLiuqinInput.a)',
        },
        {
            'symbol': 'liuqin_touch_hid_allocate',
            'category': 'input',
            'provider_files': ['drivers/board/liuqin/input/KeyboardCover.cpp'],
            'provider_pattern': r'extern\s+"C"\s+IOService\s*\*\s*liuqin_touch_hid_allocate\s*\(\s*void\s*\)\s*\{',
            'consumer_files': ['drivers/board/liuqin/input/LiuqinKeyboard.cpp'],
            'consumer_pattern': r'liuqin_touch_hid_allocate\s*\(',
            'linkage': 'strong (libLiuqinInput.a)',
        },
        {
            'symbol': 'liuqin_input_start',
            'category': 'input',
            'provider_files': ['drivers/board/liuqin/input/LiuqinKeyboard.cpp'],
            'provider_pattern': r'extern\s+"C"\s+void\s+liuqin_input_start\s*\(\s*void\s*\)\s*\{',
            'consumer_files': ['drivers/board/liuqin/backlight/LiuqinBacklight.cpp'],
            'consumer_pattern': r'liuqin_input_start\s*\(',
            'linkage': 'strong (board entrypoint)',
        },
        {
            'symbol': 'liuqin_touch_start',
            'category': 'input',
            'provider_files': ['drivers/board/liuqin/input/LiuqinTouch.cpp'],
            'provider_pattern': r'extern\s+"C"\s+void\s+liuqin_touch_start\s*\(\s*void\s*\)\s*\{',
            'consumer_files': ['drivers/board/liuqin/input/LiuqinKeyboard.cpp', 'drivers/board/liuqin/input/LiuqinInputBoard.h'],
            'consumer_pattern': r'liuqin_touch_start\s*\(',
            'linkage': 'strong (libLiuqinInput.a)',
        },
        {
            'symbol': 'liuqin_backlight_start',
            'category': 'input-backlight',
            'provider_files': ['drivers/board/liuqin/backlight/LiuqinBacklight.cpp'],
            'provider_pattern': r'extern\s+"C"\s+void\s+liuqin_backlight_start\s*\(\s*void\s*\)\s*\{',
            'consumer_files': ['drivers/board/liuqin/input/LiuqinKeyboard.cpp', 'drivers/board/liuqin/input/LiuqinInputBoard.h'],
            'consumer_pattern': r'liuqin_backlight_start\s*\(',
            'linkage': 'strong (libLiuqinInput.a)',
        },
        {
            'symbol': 'liuqin_buttons_start',
            'category': 'input',
            'provider_files': ['drivers/board/liuqin/input/LiuqinButtons.cpp'],
            'provider_pattern': r'extern\s+"C"\s+void\s+liuqin_buttons_start\s*\(\s*void\s*\)\s*\{',
            'consumer_files': ['drivers/board/liuqin/input/LiuqinKeyboard.cpp', 'drivers/board/liuqin/input/LiuqinInputBoard.h'],
            'consumer_pattern': r'liuqin_buttons_start\s*\(',
            'linkage': 'strong (libLiuqinInput.a)',
        },
        {
            'symbol': 'sheng_ethernet_wifi_attach',
            'category': 'wireless',
            'provider_files': ['drivers/soc/network/identity/LiuqinIdentityEthernet.cpp'],
            'provider_pattern': r'extern\s+"C"\s+bool\s+sheng_ethernet_wifi_attach\s*\(',
            'consumer_files': ['drivers/soc/wifi/wcn6855/LiuqinWifiNet.cpp'],
            'consumer_pattern': r'sheng_ethernet_wifi_attach\s*\(',
            'linkage': 'strong (libLiuqinWirelessBoard.a)',
        },
        {
            'symbol': 'sheng_wifi_net_start',
            'category': 'wireless',
            'provider_files': ['drivers/soc/wifi/wcn6855/LiuqinWifiNet.cpp'],
            'provider_pattern': r'extern\s+"C"\s+void\s+sheng_wifi_net_start\s*\(',
            'consumer_files': ['drivers/soc/wifi/wcn6855/LiuqinWifiPcie.cpp'],
            'consumer_pattern': r'sheng_wifi_net_start\s*\(',
            'linkage': 'strong (libLiuqinWirelessBoard.a)',
        },
        {
            'symbol': 'liuqin_wcn_power_get',
            'category': 'wireless',
            'provider_files': ['drivers/common/wcn/LiuqinWcnPower.cpp'],
            'provider_pattern': r'extern\s+"C"\s+int\s+liuqin_wcn_power_get\s*\(',
            'consumer_files': ['drivers/soc/wifi/wcn6855/LiuqinWifiPcie.cpp', 'drivers/soc/bluetooth/wcn6855/LiuqinBluetooth.cpp'],
            'consumer_pattern': r'liuqin_wcn_power_get\s*\(',
            'linkage': 'strong (libLiuqinWirelessBoard.a)',
        },
        {
            'symbol': 'liuqin_gpu_bringup_start',
            'category': 'gpu',
            'provider_files': ['drivers/soc/gpu/adreno730/LiuqinGpuBringup.cpp'],
            'provider_pattern': r'extern\s+"C"\s+void\s+liuqin_gpu_bringup_start\s*\(\s*void\s*\)\s*\{',
            'consumer_files': ['drivers/soc/gpu/adreno730/LiuqinGpuBringup.cpp'],
            'consumer_pattern': r'liuqin_gpu_bringup_start',
            'linkage': 'strong (libLiuqinGpu.a board entrypoint)',
        },
        {
            'symbol': 'native_ram_block_gpu_addon',
            'category': 'gpu-storage-bridge',
            'provider_files': ['drivers/soc/gpu/adreno730/LiuqinGpuBringup.cpp'],
            'provider_pattern': r'extern\s+"C"\s+int\s+native_ram_block_gpu_addon\s*\(',
            'consumer_files': ['kernel/patches/xnu-12377.121.6/base/zzy-native-gpu-addon-mount.patch'],
            'consumer_pattern': r'extern\s+int\s+native_ram_block_gpu_addon\s*\(',
            'linkage': 'strong / weak_import (kernel <-> libLiuqinGpu.a / libRamBlock.a)',
        },
        {
            'symbol': 'native_legacy_display_allocate',
            'category': 'display',
            'provider_files': ['drivers/soc/display/dpu/NativeLegacyDisplay.cpp'],
            'provider_pattern': r'IOService\s*\*\s*native_legacy_display_allocate\s*\(\s*void\s*\)\s*\{',
            'consumer_files': ['drivers/soc/display/dpu/NativeLegacyDisplay.cpp'],
            'consumer_pattern': r'extern\s+"C"\s+IOService\s*\*\s*native_legacy_display_allocate\s*\(',
            'linkage': 'strong (libLiuqinDisplay.a)',
        },
        {
            'symbol': 'liuqin_data_open',
            'category': 'storage',
            'provider_files': ['drivers/soc/storage/ufs/LiuqinDataTransport.inc'],
            'provider_pattern': r'^liuqin_data_open\s*\(',
            'consumer_files': ['drivers/soc/storage/ufs/PersistentData.inc'],
            'consumer_pattern': r'liuqin_data_open\s*\(',
            'linkage': 'strong (libLiuqinStorage.a / XNU UFS transport)',
        },
        {
            'symbol': 'liuqin_data_io',
            'category': 'storage',
            'provider_files': ['drivers/soc/storage/ufs/LiuqinDataTransport.inc'],
            'provider_pattern': r'^liuqin_data_io\s*\(',
            'consumer_files': ['drivers/soc/storage/ufs/PersistentData.inc'],
            'consumer_pattern': r'liuqin_data_io\s*\(',
            'linkage': 'strong (libLiuqinStorage.a / XNU UFS transport)',
        },
        {
            'symbol': 'liuqin_data_sync',
            'category': 'storage',
            'provider_files': ['drivers/soc/storage/ufs/LiuqinDataTransport.inc'],
            'provider_pattern': r'^liuqin_data_sync\s*\(',
            'consumer_files': ['drivers/soc/storage/ufs/PersistentData.inc'],
            'consumer_pattern': r'liuqin_data_sync\s*\(',
            'linkage': 'strong (libLiuqinStorage.a / XNU UFS transport)',
        },
        {
            'symbol': 'liuqin_data_finish',
            'category': 'storage',
            'provider_files': ['drivers/soc/storage/ufs/LiuqinDataTransport.inc'],
            'provider_pattern': r'^liuqin_data_finish\s*\(',
            'consumer_files': ['drivers/soc/storage/ufs/PersistentData.inc'],
            'consumer_pattern': r'liuqin_data_finish\s*\(',
            'linkage': 'strong (libLiuqinStorage.a / XNU UFS transport)',
        },
        {
            'symbol': 'liuqin_audio_start',
            'category': 'audio',
            'provider_files': ['drivers/soc/audio/sm8475/LiuqinAudioDriver.cpp'],
            'provider_pattern': r'extern\s+"C"\s+void\s+liuqin_audio_start\s*\(\s*void\s*\)',
            'consumer_files': ['drivers/soc/audio/sm8475/LiuqinAudioDriver.cpp'],
            'consumer_pattern': r'liuqin_audio_start',
            'linkage': 'strong (libLiuqinAudio.a board entrypoint)',
        },
        {
            'symbol': 'liuqin_power_manager_start',
            'category': 'power',
            'provider_files': ['drivers/soc/power/sm8475/LiuqinPowerManager.cpp'],
            'provider_pattern': r'extern\s+"C"\s+int\s+liuqin_power_manager_start\s*\(',
            'consumer_files': ['drivers/soc/power/sm8475/LiuqinPowerManager.cpp'],
            'consumer_pattern': r'liuqin_power_manager_start',
            'linkage': 'strong (libLiuqinPower.a board entrypoint)',
        },
        {
            'symbol': 'armcpu_spi_share',
            'category': 'irq-upstream',
            'provider_upstream': 'drivers.ArmCpu (ArmCpu.cpp)',
            'consumer_files': [
                'drivers/board/liuqin/input/LiuqinInputBoard.h',
                'drivers/board/liuqin/input/LiuqinKeyboard.cpp',
                'drivers/board/liuqin/input/LiuqinTouch.cpp',
            ],
            'consumer_pattern': r'armcpu_spi_share\s*\(',
            'linkage': 'weak_import (provided by libArmCpu.a)',
        },
        {
            'symbol': 'armcpu_spi_attach',
            'category': 'irq-upstream',
            'provider_upstream': 'drivers.ArmCpu (ArmCpu.cpp)',
            'consumer_files': [
                'drivers/board/liuqin/input/LiuqinButtons.cpp',
                'drivers/soc/wifi/wcn6855/LiuqinWifiPcie.cpp',
            ],
            'consumer_pattern': r'armcpu_spi_attach\s*\(',
            'linkage': 'weak_import (provided by libArmCpu.a)',
        },
        {
            'symbol': 'liuqin_fb_mark',
            'category': 'display-diag',
            'provider_upstream': 'optional liuqin debug mirror (weak in ArmCpu.patch)',
            'consumer_files': ['drivers/common/patches/ArmCpu.patch'],
            'consumer_pattern': r'void\s+liuqin_fb_mark\s*\(.*weak',
            'linkage': 'weak (optional board liveness hook)',
        },
    ]

    contracts: list[dict[str, Any]] = []
    all_ok = True
    for spec in contracts_spec:
        if 'provider_files' in spec:
            providers = _scan_files_for_symbol(spec['provider_files'], spec['provider_pattern'])
            provider_ok = len(providers) > 0
        else:
            providers = [{'upstream': spec['provider_upstream']}]
            provider_ok = True
        consumers = _scan_files_for_symbol(spec['consumer_files'], spec['consumer_pattern'])
        consumer_ok = len(consumers) > 0
        ok = provider_ok and consumer_ok
        if not ok:
            all_ok = False
        contracts.append({
            'symbol': spec['symbol'],
            'category': spec['category'],
            'linkage': spec['linkage'],
            'ok': ok,
            'providers': providers,
            'consumers': consumers,
        })

    # Audit pinned 26C5035r static ABI fixtures in repo
    alock = load_toml(APPLE_LOCK)['source']['26C5035r']
    expected_kc_sha = alock['kernelcache_decompressed_sha256']
    abi_assets: dict[str, Any] = {}

    if AES_BINDINGS_S.is_file():
        aes_bindings = re.findall(r'^\s*\.set\s+(\S+)\s*,\s*(0x[0-9a-fA-F]+)\s*$', AES_BINDINGS_S.read_text(encoding='utf-8'), re.M)
        aes_ok = len(aes_bindings) == 22 and any(n == '__ZN16IOAESAccelerator10gMetaClassE' for n, _ in aes_bindings)
        abi_assets['native_aes_original_bindings'] = {
            'path': str(AES_BINDINGS_S.relative_to(ROOT)),
            'bindings_count': len(aes_bindings),
            'sha256': sha256_file(AES_BINDINGS_S),
            'ok': aes_ok,
        }
        if not aes_ok:
            all_ok = False
    else:
        abi_assets['native_aes_original_bindings'] = {'ok': False, 'error': 'missing'}
        all_ok = False

    for key, path, expected_size_key, expected_size_val in (
        ('ioaccelerator_abi_26C5035r', ACCEL_ABI_JSON, 'instance_bytes', 136),
        ('iohiddevice_abi_26C5035r', HID_ABI_JSON, 'instance_size', '0xd0'),
    ):
        if path.is_file():
            doc = json.loads(path.read_text(encoding='utf-8'))
            ok = (
                doc.get('kernelcache_sha256') == expected_kc_sha
                and doc.get(expected_size_key) == expected_size_val
            )
            abi_assets[key] = {
                'path': str(path.relative_to(ROOT)),
                'kernelcache_sha256': doc.get('kernelcache_sha256'),
                expected_size_key: doc.get(expected_size_key),
                'sha256': sha256_file(path),
                'ok': ok,
            }
            if not ok:
                all_ok = False
        else:
            abi_assets[key] = {'ok': False, 'error': 'missing'}
            all_ok = False

    return {
        'all_contracts_valid': all_ok,
        'checked_symbols': len(contracts),
        'contracts': contracts,
        'abi_assets': abi_assets,
    }


def build_inventory() -> dict[str, Any]:
    """Build the complete deterministic prelink dependency graph for liuqin macOS 27.3 (26C5035r)."""
    klock = load_toml(KERNEL_LOCK)['xnu']
    alock = load_toml(APPLE_LOCK)
    dlock = load_toml(DRIVERS_LOCK)
    kblock = load_toml(KERNEL_BUILD_LOCK)
    plcfg = load_toml(PRELINK_CONFIG)

    # 1. Base XNU & 99 patches
    patch_rels = [
        line.strip() for line in PATCH_SERIES.read_text(encoding='utf-8').splitlines()
        if line.strip() and not line.strip().startswith('#')
    ]
    series_hash = hashlib.sha256()
    series_hash.update(klock['commit'].encode('utf-8'))
    patch_layers: dict[str, int] = {}
    missing_patches: list[str] = []
    for rel in patch_rels:
        p = PATCH_SERIES.parent / rel
        layer = rel.split('/', 1)[0] if '/' in rel else 'root'
        patch_layers[layer] = patch_layers.get(layer, 0) + 1
        if p.is_file():
            series_hash.update(rel.encode('utf-8'))
            series_hash.update(p.read_bytes())
        else:
            missing_patches.append(rel)

    config_fragments: dict[str, dict[str, str]] = {}
    for cfg_name in ('common.config', 'macos-27.3.config', 'sm8475.config'):
        cfg_path = ROOT / 'kernel/config' / cfg_name
        if cfg_path.is_file():
            entries: dict[str, str] = {}
            for raw in cfg_path.read_text(encoding='utf-8').splitlines():
                line = raw.strip()
                if not line or line.startswith('#') or '=' not in line:
                    continue
                k, v = line.split('=', 1)
                entries[k.strip()] = v.strip().strip('"')
            config_fragments[cfg_name] = entries

    # 2. Local board & SoC static archives
    storage_dir = ROOT / 'drivers/soc/storage/ufs'
    storage_local_files = sorted(
        str(p.relative_to(ROOT)) for p in storage_dir.iterdir()
        if p.is_file() and p.suffix in ('.cpp', '.c', '.inc', '.h', '.sh')
    )
    local_archives_spec: list[dict[str, Any]] = [
        {
            'archive': 'libLiuqinInput.a',
            'builder': 'xnu_compile.py',
            'local_sources': [
                'drivers/common/geni/GeniI2c.c',
                'drivers/board/liuqin/input/Wn8030.c',
                'drivers/board/liuqin/input/LiuqinKeyboard.cpp',
                'drivers/board/liuqin/input/LiuqinTouch.cpp',
                'drivers/board/liuqin/input/LiuqinButtons.cpp',
                'drivers/board/liuqin/input/KeyboardCover.cpp',
                'drivers/board/liuqin/backlight/LiuqinBacklight.cpp',
            ],
            'upstream_sources': ['QcomGeniSpi/GeniSpi.c', 'ShengNovatekTouch/NvtProtocol.c'],
            'apple_oss_headers': ['IOHIDFamily', 'IOGraphics', 'libpthread'],
        },
        {
            'archive': 'libLiuqinGpu.a',
            'builder': 'xnu_compile.py',
            'local_sources': [
                'drivers/common/smmu/LiuqinSmmu4KStreams.c',
                'drivers/soc/gpu/adreno730/LiuqinGmu.c',
                'drivers/soc/gpu/adreno730/LiuqinGmuVotes.c',
                'drivers/soc/gpu/adreno730/LiuqinGpuBringup.cpp',
            ],
            'upstream_sources': [],
            'upstream_header_deps': ['Sm8550Common', 'AdrenoFirmware', 'AdrenoPM4', 'ArmSmmu4K', 'Adreno740'],
            'defines': ['-DNATIVE_GPU_BUILD_ID=0x4c495551494e3733ULL'],
        },
        {
            'archive': 'libLiuqinWirelessBoard.a',
            'builder': 'xnu_compile.py',
            'local_sources': [
                'drivers/common/wcn/LiuqinWcnPower.cpp',
                'drivers/soc/bluetooth/wcn6855/LiuqinBluetooth.cpp',
                'drivers/soc/wifi/wcn6855/LiuqinWifiPcie.cpp',
                'drivers/soc/wifi/wcn6855/LiuqinWifiNet.cpp',
                'drivers/soc/wifi/wcn6855/LiuqinWifiFirmware.c',
                'drivers/soc/network/identity/LiuqinIdentityEthernet.cpp',
            ],
            'upstream_sources': [],
            'upstream_header_deps': ['QcaBluetooth', 'Ath12kWifi'],
            'apple_oss_headers': ['IONetworkingFamily'],
        },
        {
            'archive': 'libLiuqinAudio.a',
            'builder': 'xnu_compile.py',
            'local_sources': [
                'drivers/soc/audio/sm8475/LiuqinAudioReach.c',
                'drivers/soc/audio/sm8475/LiuqinAudioDriver.cpp',
            ],
            'upstream_sources': [],
        },
        {
            'archive': 'libLiuqinPower.a',
            'builder': 'xnu_compile.py',
            'local_sources': [
                'drivers/soc/power/sm8475/LiuqinPmicGlink.c',
                'drivers/soc/power/sm8475/LiuqinPowerManager.cpp',
            ],
            'upstream_sources': [],
        },
        {
            'archive': 'libLiuqinDisplay.a',
            'builder': 'prelink.py compile-core',
            'local_sources': [
                'drivers/soc/display/dpu/NativeLegacyDisplay.cpp',
            ],
            'upstream_sources': ['GopFramebuffer/NativeGOPPresenter.cpp'],
            'upstream_header_deps': ['GopFramebuffer'],
            'notes': 'Uses generated OriginalLegacyFramebufferABI.h (26C5035r IOMobileFramebufferLegacy size 0x23a0, NATIVE_LEGACY_MACOS=1)',
        },
        {
            'archive': 'libLiuqinStorage.a',
            'builder': 'prelink.py compile-core',
            'local_sources': storage_local_files,
            'upstream_sources': [
                'ShengUfs/NativeUfs.cpp',
                'VerifiedRoot/src/verified_root.c',
                'VerifiedRoot/adapters/xnu_crypto.c',
            ],
            'apple_oss_headers': ['IOStorageFamily'],
            'defines': [
                '-DNATIVE_UFS_SOURCE_API=1',
                '-DNATIVE_VERIFIED_BLOCK=1',
                '-DNATIVE_VERIFIED_BLOCK_MULTI_POLICY=1',
                '-DNATIVE_VERIFIED_POLICY_HANDOFF=1',
                '-mgeneral-regs-only',
                '-include <storage-include>/macos-target.h (TARGET_OS_OSX=1)',
            ],
        },
    ]

    local_archives: list[dict[str, Any]] = []
    all_local_present = True
    for spec in local_archives_spec:
        src_records: list[dict[str, Any]] = []
        for rel in spec['local_sources']:
            p = ROOT / rel
            exists = p.is_file()
            if not exists:
                all_local_present = False
            src_records.append({
                'path': rel,
                'exists': exists,
                'sha256': sha256_file(p) if exists else None,
            })
        item = dict(spec)
        item['local_sources'] = src_records
        local_archives.append(item)

    # 3. All pinned upstream UniXNU driver/kit/reference repos from pins/drivers.lock.toml
    upstream_repos: list[dict[str, Any]] = []
    all_patches_present = not missing_patches
    for group in ('drivers', 'kits', 'reference'):
        for name, entry in dlock.get(group, {}).items():
            patch_rel = entry.get('patch')
            patch_info = None
            if patch_rel:
                pp = ROOT / patch_rel
                p_exists = pp.is_file()
                if not p_exists:
                    all_patches_present = False
                patch_info = {
                    'path': patch_rel,
                    'exists': p_exists,
                    'sha256': sha256_file(pp) if p_exists else None,
                }
            meta = UPSTREAM_ROLES.get(name, {'role': 'unclassified', 'archive': None, 'sources': [], 'defines': []})
            upstream_repos.append({
                'group': group,
                'name': name,
                'url': entry['url'],
                'commit': entry['commit'],
                'patch': patch_info,
                'role': meta['role'],
                'archive': meta['archive'],
                'sources': meta.get('sources', []),
                'defines': meta.get('defines', []),
                'notes': meta.get('notes', ''),
            })

    # 4. Prelink closure & Apple pin cross-check
    apple_src = alock['source']['26C5035r']
    roots_raw: list[str] = plcfg['prelink']['roots']
    included_roots = [r for r in roots_raw if not r.startswith('!')]
    excluded_roots = [r[1:] for r in roots_raw if r.startswith('!')]
    kc_sha_consistent = (
        apple_src['kernelcache_decompressed_sha256']
        == plcfg['prelink']['kernelcache_sha256']
        == kblock['desktop_collection']['decompressed_sha256']
    )

    symbol_audit = audit_symbol_contracts()

    return {
        'schema_version': 1,
        'board': 'liuqin',
        'target_os': {
            'product': apple_src['product'],
            'version': apple_src['version'],
            'build': apple_src['build'],
            'device_class': apple_src['device_class'],
            'kernelcache_member': apple_src['kernelcache_member'],
            'kernelcache_decompressed_sha256': apple_src['kernelcache_decompressed_sha256'],
            'kernelcache_sha256_consistent_across_locks': kc_sha_consistent,
            'proprietary_binaries_embedded': False,
        },
        'base_kernel': {
            'output_name': 'kernel.development.arm64e',
            'version': klock['version'],
            'url': klock['url'],
            'commit': klock['commit'],
            'arch': klock['arch'],
            'target': klock['target'],
            'darwin': klock['darwin'],
            'ios_version': klock['ios_version'],
            'patch_count': len(patch_rels),
            'patch_layers': patch_layers,
            'missing_patches': missing_patches,
            'patch_series_sha256': series_hash.hexdigest(),
            'configs': config_fragments,
            'container_image': f"{kblock['container']['registry']}:{kblock['container']['image'].split(':', 1)[1]}",
        },
        'apple_oss_headers': {
            name: {'ref': e['ref'], 'commit': e['commit'], 'url': e['url']}
            for name, e in sorted(alock.get('apple_oss_headers', {}).items())
        },
        'local_archives': local_archives,
        'upstream_repositories': upstream_repos,
        'prelink_closure': {
            'build': plcfg['prelink']['build'],
            'early_security_init': plcfg['prelink']['early_security_init'],
            'roots_total': len(roots_raw),
            'roots_included_count': len(included_roots),
            'roots_excluded': excluded_roots,
            'roots': roots_raw,
            'layout_gates': {
                'text_vmsize_cap': hex(plcfg['layout_gates']['text_vmsize_cap']),
                'data_vmsize_cap': hex(plcfg['layout_gates']['data_vmsize_cap']),
                'min_text_const_vma': hex(plcfg['layout_gates']['min_text_const_vma']),
            },
        },
        'symbol_contracts': symbol_audit,
        'summary': {
            'all_local_sources_present': all_local_present,
            'all_patches_present': all_patches_present,
            'kernelcache_sha256_consistent': kc_sha_consistent,
            'all_symbol_contracts_valid': symbol_audit['all_contracts_valid'],
            'local_archives_count': len(local_archives),
            'upstream_repositories_count': len(upstream_repos),
            'ok': all_local_present and all_patches_present and kc_sha_consistent and symbol_audit['all_contracts_valid'],
        },
    }


# ---------------------------------------------------------------------------
# Subcommand 2: compile-core (reuses xnu_compile.py compile recipes)
# ---------------------------------------------------------------------------

def ptrauth_string_discriminator(name: str) -> int:
    """Clang ptrauth_string_discriminator (SipHash-2-4 with fixed Clang key, mod 0xffff + 1)."""
    mask = (1 << 64) - 1

    def rotl(x: int, bits: int) -> int:
        return ((x << bits) | (x >> (64 - bits))) & mask

    key = bytes([0xB5, 0xD4, 0xC9, 0xEB, 0x79, 0x10, 0x4A, 0x79, 0x6F, 0xEC, 0x8B, 0x1B, 0x42, 0x87, 0x81, 0xD4])
    k0, k1 = struct.unpack('<2Q', key)
    v = [0x736F6D6570736575 ^ k0, 0x646F72616E646F6D ^ k1, 0x6C7967656E657261 ^ k0, 0x7465646279746573 ^ k1]

    def rounds(count: int) -> None:
        for _ in range(count):
            v[0] = (v[0] + v[1]) & mask
            v[1] = rotl(v[1], 13) ^ v[0]
            v[0] = rotl(v[0], 32)
            v[2] = (v[2] + v[3]) & mask
            v[3] = rotl(v[3], 16) ^ v[2]
            v[0] = (v[0] + v[3]) & mask
            v[3] = rotl(v[3], 21) ^ v[0]
            v[2] = (v[2] + v[1]) & mask
            v[1] = rotl(v[1], 17) ^ v[2]
            v[2] = rotl(v[2], 32)

    raw = name.encode('utf-8')
    full = len(raw) & ~7
    for i in range(0, full, 8):
        m = struct.unpack_from('<Q', raw, i)[0]
        v[3] ^= m
        rounds(2)
        v[0] ^= m
    tail = (len(raw) << 56) & mask
    for i, b in enumerate(raw[full:]):
        tail |= b << (8 * i)
    v[3] ^= tail
    rounds(2)
    v[0] ^= tail
    v[2] ^= 0xFF
    rounds(4)
    return (v[0] ^ v[1] ^ v[2] ^ v[3]) % 0xFFFF + 1


def generate_legacy_display_abi(
    out_dir: Path,
    abi_json: Path | None = None,
) -> dict[str, Any]:
    """Generate OriginalLegacyFramebufferABI.h (and bindings .S when full 26C5035r ABI JSON is supplied)."""
    out_dir.mkdir(parents=True, exist_ok=True)
    header_path = out_dir / 'OriginalLegacyFramebufferABI.h'

    if abi_json is not None and abi_json.is_file():
        expected_sha = load_toml(APPLE_LOCK)['source']['26C5035r']['kernelcache_decompressed_sha256']
        abi = json.loads(abi_json.read_text(encoding='utf-8'))
        if abi.get('kernelcache_sha256') != expected_sha:
            raise ValueError(
                f'{abi_json}: kernelcache_sha256={abi.get("kernelcache_sha256")} != pinned {expected_sha}'
            )
        base = int(abi.get('base_slots', 272))
        slide = int(abi['collection_slide'], 16)
        slots = [(int(t, 16), int(d, 16)) for t, d in abi['slots']]
        d_off, r_off, n_off = abi['display'], abi['request'], abi.get('notify', {})
        protos = abi['prototypes']
        by_slot = {slot: name for name, slot in abi['methods'].items()}
        pure_target = int(abi['pure_target'], 16)
        pure = {i for i, (t, _) in enumerate(slots) if t == pure_target}
        renames: list[str] = []
        for base_name, (renamed, suffix) in abi['names'].items():
            mangled = f'_ZN25IOMobileFramebufferLegacy{len(renamed)}{renamed}{suffix}'
            slot = abi['methods'].get(base_name) or int(base_name.removeprefix('opaque'))
            actual_disc = ptrauth_string_discriminator(mangled)
            if actual_disc != slots[slot][1]:
                raise ValueError(
                    f'{abi_json}: discriminator mismatch for {renamed} slot {slot}: '
                    f'{actual_disc:#x} != {slots[slot][1]:#x}'
                )
            renames.append(f'#define {base_name} {renamed}\n')
        leaves = ' '.join(f'LEAF({i})' for i in abi.get('leaves', []))
        inst_size = abi['instance_size']
        vtable_lines = []
        for i in range(base, len(slots)):
            if i in by_slot:
                vtable_lines.append(f' virtual {protos[by_slot[i]]};')
            elif i in pure:
                vtable_lines.append(f' virtual __attribute__((noreturn)) void opaque{i}()=0;')
            else:
                vtable_lines.append(
                    f' virtual __attribute__((deprecated("Unclassified ABI: never call from source"))) void opaque{i}();'
                )
        mode = 'full-26C5035r-abi-json'
        extra_asm: list[Path] = []
        bindings = {name: int(va, 16) + slide for name, va in abi.get('bindings', {}).items()}
        data_syms = {'__ZN25IOMobileFramebufferLegacy10gMetaClassE', '__ZTV25IOMobileFramebufferLegacy'}
        text_lines = ['.text', '.p2align 2']
        addr_lines: list[str] = []
        for sym, va in sorted(bindings.items()):
            if sym in data_syms:
                addr_lines.append(f'.globl {sym}\n.set {sym}, {va:#x}')
            else:
                addr_lines.append(f'.globl {sym}.original\n.set {sym}.original, {va:#x}')
                text_lines.append(f'.globl {sym}\n{sym}:\n bti c\n b {sym}.original')
        bind_s = out_dir / 'original-bindings.S'
        addr_s = out_dir / 'original-addresses.S'
        bind_s.write_text('\n'.join(text_lines) + '\n', encoding='utf-8')
        addr_s.write_text('\n'.join(addr_lines) + '\n', encoding='utf-8')
        extra_asm = [bind_s, addr_s]
    else:
        d_off = LEGACY_DISPLAY_26C5035R_DEFAULTS['display']
        r_off = LEGACY_DISPLAY_26C5035R_DEFAULTS['request']
        n_off = LEGACY_DISPLAY_26C5035R_DEFAULTS['notify']
        inst_size = hex(LEGACY_DISPLAY_26C5035R_DEFAULTS['instance_size'])
        renames = []
        leaves = ''
        vtable_lines = [f' virtual {proto};' for proto in LEGACY_DISPLAY_26C5035R_DEFAULTS['prototypes']]
        mode = 'compile-only-26C5035r-header'
        extra_asm = []

    header = (
        '// SPDX-License-Identifier: BSD-2-Clause-Patent\n'
        f'// Generated by tools/build-support/prelink.py ({mode}) for macOS 27.3 (26C5035r).\n'
        '#pragma once\n'
        '#include <IOKit/IOService.h>\n'
        '#include <libkern/libkern.h>\n'
        'extern "C" OSObject *native_legacy_default_surface_create(OSObject *,uint32_t,uint32_t);\n'
        'struct OriginalLegacySwapRequest;\n'
        'struct OriginalLegacyStateRequest {uint32_t skipRequested,requested,skipPowered,powered;uint8_t changed;uint8_t pad[11];};\n'
        f'static constexpr unsigned kLegacyVsyncClients={d_off["vsync_clients"]};\n'
        f'static constexpr unsigned kRequestRect0={r_off["rect0"]},kRequestRect1={r_off["rect1"]},'
        f'kRequestMasks={r_off["masks"]},kRequestOptions={r_off["options"]},'
        f'kRequestDims={r_off["dims"]},kRequestSurfaces={r_off["surfaces"]},kRequestNext={r_off["next"]};\n'
        f'#define NATIVE_LEGACY_LEAVES(LEAF) {leaves}\n'
        '#define NATIVE_LEGACY_DEFAULT_SURFACE 1\n'
        '#define NATIVE_LEGACY_CANCEL_SWAPS 1\n'
        '#define NATIVE_LEGACY_MACOS 1\n'
        f'static constexpr unsigned kLegacyCurrentSwap={d_off["current"]};\n'
        f'static constexpr unsigned kRequestDropReasons={r_off.get("drop_reasons", 0)},'
        f'kRequestSwapInfoA={r_off.get("swap_info_a", 0)},kRequestSwapInfoB={r_off.get("swap_info_b", 0)};\n'
        f'static constexpr unsigned kLegacySwapInfoTime={d_off.get("swap_info_time", 0)},'
        f'kLegacySwapInfoHeld={d_off.get("swap_info_held", 0)};\n'
        f'static constexpr unsigned kNotifyAsyncReference={n_off.get("async_reference", 0)},'
        f'kNotifyMask={n_off.get("mask", 0)},kNotifyLastTime={n_off.get("last_time", 0)};\n'
        f'static constexpr unsigned kLegacyDefaultSurface={d_off["default_surface"]};\n'
        + ''.join(renames)
        + 'class IOMobileFramebufferLegacy : public IOService {\n'
        ' OSDeclareAbstractStructors(IOMobileFramebufferLegacy)\n'
        f' unsigned char originalPrivate[{inst_size}-sizeof(IOService)];\n'
        'public:\n'
        ' bool installDefaultSurface(uint32_t width,uint32_t height) {\n'
        '  auto self=reinterpret_cast<unsigned char *>(this);\n'
        '  OSObject *root=nullptr,*surface=nullptr;\n'
        '  memcpy(&surface,self+kLegacyDefaultSurface,sizeof(surface));\n'
        '  if(surface)return true;\n'
        f'  memcpy(&root,self+{d_off["surface_root"]},sizeof(root));\n'
        '  if(!root)return false;\n'
        '  surface=native_legacy_default_surface_create(root,width,height);\n'
        '  if(!surface)return false;\n'
        '  memcpy(self+kLegacyDefaultSurface,&surface,sizeof(surface));\n'
        '  return true;\n'
        ' }\n'
        ' void installBootDimensions(uint32_t width,uint32_t height) {\n'
        f'  memcpy(reinterpret_cast<unsigned char *>(this)+{d_off["width"]},&width,4);'
        f'memcpy(reinterpret_cast<unsigned char *>(this)+{d_off["height"]},&height,4);\n'
        ' }\n'
        ' const OriginalLegacySwapRequest *pendingSwapRequest() const {\n'
        '  const OriginalLegacySwapRequest *request=nullptr;\n'
        f'  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+{d_off["head"]},sizeof(request));return request;\n'
        ' }\n'
        ' const OriginalLegacySwapRequest *queuedAfter(const OriginalLegacySwapRequest *request) const {\n'
        '  if(!request)return nullptr;\n'
        '  const OriginalLegacySwapRequest *next=nullptr;\n'
        '  memcpy(&next,reinterpret_cast<const unsigned char *>(request)+kRequestNext,sizeof(next));return next;\n'
        ' }\n'
        ' bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {\n'
        '  auto self=reinterpret_cast<unsigned char *>(this);\n'
        '  auto bytes=reinterpret_cast<const unsigned char *>(request);\n'
        '  const void *current=nullptr,*head=nullptr,*tail=nullptr,*next=nullptr,*previous=nullptr;\n'
        f'  memcpy(&current,self+{d_off["current"]},8);memcpy(&head,self+{d_off["head"]},8);memcpy(&tail,self+{d_off["tail"]},8);\n'
        f'  if(!request || current || head!=request)return false;\n'
        f'  memcpy(&next,bytes+{r_off["next"]},8);memcpy(&previous,bytes+{r_off["prev"]},8);\n'
        f'  if(previous!=self+{d_off["head"]})return false;\n'
        '  if(next) {\n'
        f'   const void *link=self+{d_off["head"]};\n'
        f'   memcpy(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(next))+{r_off["prev"]},&link,8);\n'
        f'  }} else if(tail!=bytes+{r_off["next"]})return false;\n'
        f'  memcpy(self+{d_off["current"]},&request,8);\n'
        f'  if(next) {{memcpy(self+{d_off["head"]},&next,8);}}\n'
        f'  else {{const void *empty=nullptr,*emptyTail=self+{d_off["head"]};'
        f'memcpy(self+{d_off["head"]},&empty,8);memcpy(self+{d_off["tail"]},&emptyTail,8);}}\n'
        '  return true;\n'
        ' }\n'
        ' void free() override;\n'
        ' bool init(OSDictionary *properties=nullptr) override;\n'
        ' IOReturn setProperties(OSObject *) override;\n'
        ' void systemWillShutdown(IOOptionBits) override;\n'
        ' IOService *probe(IOService *,SInt32 *) override;\n'
        ' bool start(IOService *) override;\n'
        ' void stop(IOService *) override;\n'
        ' IOWorkLoop *getWorkLoop() const override;\n'
        ' IOReturn newUserClient(task_t,void *,UInt32,IOUserClient **) override;\n'
        ' IOReturn setPowerState(unsigned long,IOService *) override;\n'
        + '\n'.join(vtable_lines)
        + '\n};\n'
        f'static_assert(sizeof(IOMobileFramebufferLegacy)=={inst_size},"Actual original instance extent");\n'
    )
    header_path.write_text(header, encoding='utf-8')
    return {
        'mode': mode,
        'header': header_path,
        'extra_asm': extra_asm,
        'header_sha256': sha256_file(header_path),
    }


def _build_toolchain_env(work_dir: Path, toolchain: Path, jobs: int) -> dict[str, str]:
    clt = toolchain / 'CommandLineTools/usr'
    xctoolchain = toolchain / 'XcodeDefault.xctoolchain/usr'
    real_clang = toolchain / 'llvm/bin/clang'
    for req in (real_clang, clt / 'bin/ld', clt / 'bin/ar', clt / 'bin/nm', clt / 'bin/lipo', Path('/usr/bin/xcrun')):
        if not req.exists():
            raise FileNotFoundError(
                f'Required arm64e cross-toolchain binary missing: {req} '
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


def _load_compile_record(path: Path) -> dict[str, Any]:
    raw = path.read_text(encoding='utf-8').strip().rstrip(',')
    return json.JSONDecoder().raw_decode(raw)[0]


def _make_cmd_from_recipe(
    recipe: dict[str, Any],
    src: Path,
    out_o: Path,
    extra_flags: list[str],
    prepend_flags: list[str] | None = None,
) -> list[str]:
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


def compile_core_stack(
    work_dir: Path,
    out_dir: Path,
    toolchain: Path,
    *,
    jobs: int = 4,
    display_abi_json: Path | None = None,
    fetch_only: bool = False,
    dry_run: bool = False,
) -> dict[str, Any]:
    """Fetch/patch pinned upstream core drivers and compile libLiuqinDisplay.a, libLiuqinStorage.a, and core archives."""
    dlock = load_toml(DRIVERS_LOCK)
    alock = load_toml(APPLE_LOCK)['apple_oss_headers']
    upstream_dir = work_dir / 'upstream'

    fetch_targets: list[tuple[str, str]] = [
        ('kits', 'XnuPrelink'),
        ('kits', 'VerifiedRoot'),
        ('drivers', 'ArmCpu'),
        ('drivers', 'ArmDTPlatform'),
        ('drivers', 'DarwinBoot'),
        ('drivers', 'SoftwareAES'),
        ('drivers', 'GopFramebuffer'),
        ('drivers', 'AppleKeyStoreState'),
        ('drivers', 'RamBlock'),
        ('drivers', 'ShengUfs'),
    ]

    staged_repos: dict[str, Path] = {}
    repo_records: list[dict[str, Any]] = []
    for group, name in fetch_targets:
        entry = dlock[group][name]
        dst = upstream_dir / name
        staged_repos[name] = dst
        patch_rel = entry.get('patch')
        patch_status = 'none'
        if not dry_run:
            fetch_pinned(dst, entry['url'], entry['commit'])
            if patch_rel:
                patch_status = apply_patch_idempotent(dst, ROOT / patch_rel)
        elif patch_rel:
            patch_status = 'planned'
        repo_records.append({
            'group': group,
            'name': name,
            'commit': entry['commit'],
            'path': str(dst),
            'patch': patch_rel,
            'patch_status': patch_status,
        })

    # Local UFS sources (if any .cpp/.c files exist alongside .inc files)
    local_ufs_dir = ROOT / 'drivers/soc/storage/ufs'
    local_ufs_sources = sorted(
        p for p in local_ufs_dir.iterdir()
        if p.is_file() and p.suffix in ('.cpp', '.c')
    )

    display_abi_path = display_abi_json
    if display_abi_path is None:
        candidate = ROOT / 'tools/data/legacy-display-26C5035r.json'
        if candidate.is_file():
            display_abi_path = candidate

    archive_plans = [
        {
            'archive': 'libLiuqinDisplay.a',
            'sources': [
                str(ROOT / 'drivers/soc/display/dpu/NativeLegacyDisplay.cpp'),
                str(staged_repos['GopFramebuffer'] / 'NativeGOPPresenter.cpp'),
            ],
            'display_abi_json': str(display_abi_path) if display_abi_path else None,
        },
        {
            'archive': 'libLiuqinStorage.a',
            'sources': [
                *[str(p) for p in local_ufs_sources],
                str(staged_repos['ShengUfs'] / 'NativeUfs.cpp'),
                str(staged_repos['VerifiedRoot'] / 'src/verified_root.c'),
                str(staged_repos['VerifiedRoot'] / 'adapters/xnu_crypto.c'),
            ],
            'defines': [
                '-DNATIVE_UFS_SOURCE_API=1',
                '-DNATIVE_VERIFIED_BLOCK=1',
                '-DNATIVE_VERIFIED_BLOCK_MULTI_POLICY=1',
                '-DNATIVE_VERIFIED_POLICY_HANDOFF=1',
                '-mgeneral-regs-only',
                '-include <storage-include>/macos-target.h',
            ],
        },
        {
            'archive': 'libArmCpu.a',
            'sources': [str(staged_repos['ArmCpu'] / 'ArmCpu.cpp')],
        },
        {
            'archive': 'libArmDTPlatform.a',
            'sources': [str(staged_repos['ArmDTPlatform'] / 'ArmDTPlatform.cpp')],
        },
        {
            'archive': 'libSoftwareAES.a',
            'sources': [str(staged_repos['SoftwareAES'] / 'NativeAES.cpp')],
            'asm_sources': [str(AES_BINDINGS_S)],
            'defines': ['-DNATIVE_AES_DARWIN26=1'],
        },
        {
            'archive': 'libGopFramebuffer.a',
            'sources': [str(staged_repos['GopFramebuffer'] / 'NativeGOPPresenter.cpp')],
        },
        {
            'archive': 'libAppleKeyStoreState.a',
            'sources': [str(staged_repos['AppleKeyStoreState'] / 'NativeKeyStoreEvents.cpp')],
        },
        {
            'archive': 'libRamBlock.a',
            'sources': [str(staged_repos['RamBlock'] / 'NativeRamBlock.cpp')],
            'defines': ['-include <storage-include>/macos-target.h'],
        },
    ]

    if dry_run or fetch_only:
        out_dir.mkdir(parents=True, exist_ok=True)
        plan_report = {
            'mode': 'dry-run' if dry_run else 'fetch-only',
            'work_dir': str(work_dir),
            'out_dir': str(out_dir),
            'toolchain': str(toolchain),
            'staged_repositories': repo_records,
            'uefi_loaders': [
                {
                    'name': 'DarwinBoot',
                    'path': str(staged_repos['DarwinBoot']),
                    'builder': 'tools/build-support/uefi.py (EDK II CLANGPDB AARCH64)',
                }
            ],
            'prelink_tools': [
                {
                    'name': 'XnuPrelink',
                    'path': str(staged_repos['XnuPrelink']),
                    'entrypoint': str(staged_repos['XnuPrelink'] / 'emit_prelink.py'),
                    'patch': 'drivers/common/patches/XnuPrelink.patch',
                }
            ],
            'planned_archives': archive_plans,
        }
        report_path = out_dir / 'core-drivers-manifest.json'
        report_path.write_text(json.dumps(plan_report, indent=2) + '\n', encoding='utf-8')
        return plan_report

    # Real arm64e compilation inside GHCR container using xnu_compile.py's compile records
    env = _build_toolchain_env(work_dir, toolchain, jobs)
    xnu_work = work_dir / 'xnu-work'
    fakeroot = work_dir / 'fakeroot'
    mach_dir = work_dir / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
    c_rec_path = mach_dir / 'bsd/DEVELOPMENT/bsd_init.o.json'
    cxx_rec_path = mach_dir / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
    if not c_rec_path.is_file() or not cxx_rec_path.is_file():
        raise FileNotFoundError(
            f'Missing XNU compile records under {mach_dir}; run tools/build-support/xnu_compile.py kernel first'
        )

    c_rec = _load_compile_record(c_rec_path)
    cxx_rec = _load_compile_record(cxx_rec_path)
    ar_bin = toolchain / 'CommandLineTools/usr/bin/ar'
    lipo_bin = toolchain / 'CommandLineTools/usr/bin/lipo'
    nm_bin = toolchain / 'CommandLineTools/usr/bin/nm'
    kfw_headers = fakeroot / 'System/Library/Frameworks/Kernel.framework/Versions/A/Headers'

    # Ensure pinned IOStorageFamily headers are staged with TARGET_OS_OSX=1 shim & VerifiedBlockPolicy.h
    storage_src = work_dir / 'sources/IOStorageFamily'
    fetch_pinned(storage_src, alock['IOStorageFamily']['url'], alock['IOStorageFamily']['commit'])
    storage_inc = work_dir / 'build/core-drivers/storage-include'
    storage_hdr_dst = storage_inc / 'IOKit/storage'
    storage_hdr_dst.mkdir(parents=True, exist_ok=True)
    for hdr in sorted(storage_src.glob('*.h')):
        shutil.copy2(hdr, storage_hdr_dst / hdr.name)
    tc_src = fakeroot / 'usr/include/TargetConditionals.h'
    if not tc_src.is_file():
        tc_src = LINUX_TOOLS / 'TargetConditionals.h'
    shutil.copy2(tc_src, storage_inc / 'TargetConditionals.h')
    macos_target_h = storage_inc / 'macos-target.h'
    macos_target_h.write_text(
        '/* Generated: macOS 27.3 IOStorageFamily ABI on arm64e-apple-ios27.0 kernel triple. */\n'
        '#include <TargetConditionals.h>\n'
        '#undef TARGET_OS_OSX\n'
        '#define TARGET_OS_OSX 1\n',
        encoding='utf-8',
    )
    (storage_inc / 'VerifiedBlockPolicy.h').write_text(VERIFIED_BLOCK_POLICY_H, encoding='utf-8')

    # Generate OriginalLegacyFramebufferABI.h (full ABI bindings if JSON provided, else compile-only 26C5035r header)
    display_abi_dir = work_dir / 'build/core-drivers/display-abi'
    display_abi = generate_legacy_display_abi(display_abi_dir, display_abi_path)

    failures: list[str] = []

    def compile_one_archive(
        archive_name: str,
        sources: list[Path],
        include_dirs: list[Path],
        *,
        prepend_includes: list[Path] | None = None,
        extra_flags: list[str] | None = None,
        asm_sources: list[Path] | None = None,
        strip_mod_init_for: set[str] | None = None,
    ) -> dict[str, Any] | None:
        stage = work_dir / 'build/core-drivers' / archive_name.removesuffix('.a')
        stage.mkdir(parents=True, exist_ok=True)
        objs: list[Path] = []
        inc_flags: list[str] = []
        for d in include_dirs:
            inc_flags += ['-I', str(d)]
        inc_flags += ['-I', str(xnu_work / 'osfmk'), '-idirafter', str(kfw_headers)]
        prep_flags: list[str] = []
        for d in (prepend_includes or []):
            prep_flags += ['-I', str(d)]
        all_extra = inc_flags + (extra_flags or []) + DRIVER_WERROR_FLAGS
        ok = True

        for src in sources:
            rec = c_rec if src.suffix == '.c' else cxx_rec
            out_o = stage / f'{src.stem}.o'
            cmd = _make_cmd_from_recipe(rec, src, out_o, all_extra, prepend_flags=prep_flags)
            label = str(src.relative_to(ROOT)) if src.is_relative_to(ROOT) else src.name
            print(f'  [arm64e] {archive_name}: {label}', flush=True)
            res = subprocess.run(cmd, cwd=rec['directory'], env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            if res.returncode != 0:
                msg = f'Compile failed for {src}:\n{res.stdout[-4000:]}'
                print(msg, file=sys.stderr, flush=True)
                failures.append(msg)
                ok = False
                continue
            if strip_mod_init_for and src.name in strip_mod_init_for:
                objcopy = shutil.which('llvm-objcopy')
                if objcopy:
                    late_o = stage / f'{src.stem}.late.o'
                    run_cmd([
                        objcopy,
                        '--remove-section=__DATA,__mod_init_func',
                        f'--globalize-symbol=__GLOBAL__sub_I_{src.name}',
                        out_o,
                        late_o,
                    ], env=env)
                    out_o = late_o
            objs.append(out_o)

        for asm in (asm_sources or []):
            out_o = stage / f'{asm.stem}.o'
            cmd = [
                'xcrun', 'clang', '-target', 'arm64e-apple-ios27.0',
                '-Werror', '-Wno-incompatible-sysroot', '-c', str(asm), '-o', str(out_o),
            ]
            print(f'  [arm64e] {archive_name}: {asm.name}', flush=True)
            res = subprocess.run(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            if res.returncode != 0:
                msg = f'Assemble failed for {asm}:\n{res.stdout[-4000:]}'
                print(msg, file=sys.stderr, flush=True)
                failures.append(msg)
                ok = False
                continue
            objs.append(out_o)

        if not ok:
            return None

        out_dir.mkdir(parents=True, exist_ok=True)
        archive = out_dir / archive_name
        archive.unlink(missing_ok=True)
        run_cmd([ar_bin, 'rcs', archive, *objs], env=env)
        lipo = subprocess.check_output([str(lipo_bin), '-info', str(archive)], env=env, text=True).strip()
        if 'arm64e' not in lipo:
            raise RuntimeError(f'{archive} is not arm64e: {lipo}')
        defined = [
            line for line in subprocess.check_output([str(nm_bin), '-gU', str(archive)], env=env, text=True).splitlines()
            if line.strip() and not line.endswith(':')
        ]
        struct_check = verify_macho_path(archive, require_arm64e=True, check_data_budget=False)
        if not struct_check['ok']:
            raise RuntimeError(f'Mach-O structural validation failed for {archive}: {struct_check["errors"]}')
        print(
            f'PASS: {archive_name} ({len(objs)} objects, {len(defined)} globals, {archive.stat().st_size} bytes, {lipo})',
            flush=True,
        )
        return {
            'archive': archive_name,
            'objects': [o.name for o in objs],
            'defined_globals': len(defined),
            'bytes': archive.stat().st_size,
            'sha256': struct_check['sha256'],
            'lipo': lipo,
            'verify_macho_ok': True,
        }

    built: list[dict[str, Any]] = []

    # 1. libLiuqinDisplay.a (NativeLegacyDisplay.cpp + NativeGOPPresenter.cpp + optional 26C5035r bindings)
    rec_display = compile_one_archive(
        'libLiuqinDisplay.a',
        sources=[
            ROOT / 'drivers/soc/display/dpu/NativeLegacyDisplay.cpp',
            staged_repos['GopFramebuffer'] / 'NativeGOPPresenter.cpp',
        ],
        include_dirs=[display_abi_dir, staged_repos['GopFramebuffer']],
        asm_sources=display_abi['extra_asm'],
        strip_mod_init_for=(
            {'NativeLegacyDisplay.cpp', 'NativeGOPPresenter.cpp'}
            if display_abi['mode'] == 'full-26C5035r-abi-json'
            else None
        ),
    )
    if rec_display:
        rec_display['abi_mode'] = display_abi['mode']
        built.append(rec_display)

    # 2. libLiuqinStorage.a (ShengUfs + VerifiedRoot + any local UFS C/C++ sources + IOStorageFamily TARGET_OS_OSX=1)
    rec_storage = compile_one_archive(
        'libLiuqinStorage.a',
        sources=[
            *local_ufs_sources,
            staged_repos['ShengUfs'] / 'NativeUfs.cpp',
            staged_repos['VerifiedRoot'] / 'src/verified_root.c',
            staged_repos['VerifiedRoot'] / 'adapters/xnu_crypto.c',
        ],
        prepend_includes=[storage_inc],
        include_dirs=[
            local_ufs_dir,
            staged_repos['ShengUfs'],
            staged_repos['VerifiedRoot'] / 'include',
        ],
        extra_flags=[
            '-DNATIVE_UFS_SOURCE_API=1',
            '-DNATIVE_VERIFIED_BLOCK=1',
            '-DNATIVE_VERIFIED_BLOCK_MULTI_POLICY=1',
            '-DNATIVE_VERIFIED_POLICY_HANDOFF=1',
            '-mgeneral-regs-only',
            '-include', str(macos_target_h),
        ],
    )
    if rec_storage:
        built.append(rec_storage)

    # 3. libArmCpu.a (patched ArmCpu.cpp)
    rec_armcpu = compile_one_archive(
        'libArmCpu.a',
        sources=[staged_repos['ArmCpu'] / 'ArmCpu.cpp'],
        include_dirs=[staged_repos['ArmCpu']],
    )
    if rec_armcpu:
        built.append(rec_armcpu)

    # 4. libArmDTPlatform.a
    rec_armdt = compile_one_archive(
        'libArmDTPlatform.a',
        sources=[staged_repos['ArmDTPlatform'] / 'ArmDTPlatform.cpp'],
        include_dirs=[staged_repos['ArmDTPlatform']],
    )
    if rec_armdt:
        built.append(rec_armdt)

    # 5. libSoftwareAES.a (NativeAES.cpp with -DNATIVE_AES_DARWIN26=1 + 22 original bindings)
    rec_aes = compile_one_archive(
        'libSoftwareAES.a',
        sources=[staged_repos['SoftwareAES'] / 'NativeAES.cpp'],
        include_dirs=[staged_repos['SoftwareAES']],
        extra_flags=['-DNATIVE_AES_DARWIN26=1'],
        asm_sources=[AES_BINDINGS_S],
    )
    if rec_aes:
        built.append(rec_aes)

    # 6. libGopFramebuffer.a (NativeGOPPresenter.cpp)
    rec_gop = compile_one_archive(
        'libGopFramebuffer.a',
        sources=[staged_repos['GopFramebuffer'] / 'NativeGOPPresenter.cpp'],
        include_dirs=[staged_repos['GopFramebuffer']],
    )
    if rec_gop:
        built.append(rec_gop)

    # 7. libAppleKeyStoreState.a
    rec_aks = compile_one_archive(
        'libAppleKeyStoreState.a',
        sources=[staged_repos['AppleKeyStoreState'] / 'NativeKeyStoreEvents.cpp'],
        include_dirs=[staged_repos['AppleKeyStoreState']],
    )
    if rec_aks:
        built.append(rec_aks)

    # 8. libRamBlock.a (NativeRamBlock.cpp with IOStorageFamily TARGET_OS_OSX=1)
    rec_ram = compile_one_archive(
        'libRamBlock.a',
        sources=[staged_repos['RamBlock'] / 'NativeRamBlock.cpp'],
        prepend_includes=[storage_inc],
        include_dirs=[staged_repos['RamBlock']],
        extra_flags=['-include', str(macos_target_h)],
    )
    if rec_ram:
        built.append(rec_ram)

    if failures:
        raise RuntimeError(f'{len(failures)} core driver translation unit(s) failed to compile')

    manifest = {
        'mode': 'compiled',
        'work_dir': str(work_dir),
        'out_dir': str(out_dir),
        'staged_repositories': repo_records,
        'display_abi_mode': display_abi['mode'],
        'archives': built,
    }
    manifest_path = out_dir / 'core-drivers-manifest.json'
    manifest_path.write_text(json.dumps(manifest, indent=2) + '\n', encoding='utf-8')
    print(f'Wrote core driver manifest: {manifest_path}', flush=True)
    return manifest


# ---------------------------------------------------------------------------
# Subcommand 3: prelink (XnuPrelink + LZFSE / IM4P packaging)
# ---------------------------------------------------------------------------

def _find_lzfse_tool(toolchain: Path | None = None) -> list[str]:
    if platform.system() == 'Darwin' and Path('/usr/bin/compression_tool').is_file():
        return ['/usr/bin/compression_tool', '-a', 'lzfse']
    tc = toolchain or Path(os.environ.get('UNIXNU_TOOLCHAIN', '/opt/apple-toolchain'))
    cand = tc / 'bin/lzfse'
    if cand.is_file():
        return [str(cand)]
    found = shutil.which('lzfse')
    if found:
        return [found]
    raise FileNotFoundError(
        f'lzfse binary not found in {cand} or PATH (run inside GHCR container or install lzfse)'
    )


def _decompress_apple_kernelcache_if_needed(
    apple_kc: Path,
    work_dir: Path,
    toolchain: Path | None = None,
) -> tuple[Path, str]:
    """Accept raw decompressed Mach-O, FAT Mach-O, or IM4P+LZFSE Apple kernelcache; returns (decompressed_path, input_format)."""
    raw = apple_kc.read_bytes()
    if raw[:4] == b'\xcf\xfa\xed\xfe':
        return apple_kc, 'macho64'

    work_dir.mkdir(parents=True, exist_ok=True)
    if raw[:4] == b'\xca\xfe\xba\xbe':
        count = struct.unpack_from('>I', raw, 4)[0]
        slices = [struct.unpack_from('>5I', raw, 8 + 20 * i) for i in range(count)]
        arm64 = [s for s in slices if s[0] == CPU_TYPE_ARM64]
        if len(arm64) != 1:
            raise ValueError(f'Expected 1 arm64 slice in FAT kernelcache, found {len(arm64)}')
        _, _, off, sz, _ = arm64[0]
        sliced = work_dir / 'kernelcache.decompressed'
        sliced.write_bytes(raw[off:off + sz])
        return sliced, 'fat_macho'

    if raw[:1] == b'\x30':
        _fourcc, _desc, payload = extract_im4p_payload(raw)
        if payload[:4] == b'\xcf\xfa\xed\xfe':
            out = work_dir / 'kernelcache.decompressed'
            out.write_bytes(payload)
            return out, 'im4p-macho64'
        if payload[:4] in LZFSE_MAGICS:
            lzfse_cmd = _find_lzfse_tool(toolchain)
            packed = work_dir / 'kernelcache.lzfse'
            unpacked = work_dir / 'kernelcache.unpacked'
            packed.write_bytes(payload)
            run_cmd([*lzfse_cmd, '-decode', '-i', packed, '-o', unpacked])
            packed.unlink(missing_ok=True)
            dec = unpacked.read_bytes()
            if dec[:4] == b'\xca\xfe\xba\xbe':
                count = struct.unpack_from('>I', dec, 4)[0]
                slices = [struct.unpack_from('>5I', dec, 8 + 20 * i) for i in range(count)]
                arm64 = [s for s in slices if s[0] == CPU_TYPE_ARM64]
                if len(arm64) != 1:
                    raise ValueError(f'Expected 1 arm64 slice inside IM4P/LZFSE kernelcache, found {len(arm64)}')
                _, _, off, sz, _ = arm64[0]
                dec = dec[off:off + sz]
            if dec[:4] != b'\xcf\xfa\xed\xfe':
                raise ValueError('Decompressed IM4P/LZFSE kernelcache is not a 64-bit Mach-O')
            out = work_dir / 'kernelcache.decompressed'
            out.write_bytes(dec)
            unpacked.unlink(missing_ok=True)
            return out, 'im4p-lzfse'
        raise ValueError(f'Unsupported IM4P kernelcache payload magic: {payload[:8]!r}')

    raise ValueError(f'Unsupported Apple kernelcache format ({apple_kc}, magic={raw[:8]!r})')


def build_emit_prelink_command(
    xnu_prelink_dir: Path,
    kernel_path: Path,
    apple_kc_path: Path,
    output_path: Path,
    *,
    allow_missing: bool = False,
    fileset_map: Path | None = None,
    fileset_reference: Path | None = None,
) -> list[str]:
    """Construct the exact UniXNU/XnuPrelink emit_prelink.py CLI command for 26C5035r."""
    plcfg = load_toml(PRELINK_CONFIG)['prelink']
    cmd: list[str] = [
        sys.executable,
        str(xnu_prelink_dir / 'emit_prelink.py'),
        '--kernel', str(kernel_path),
        '--prelinked', str(apple_kc_path),
        '--slide=0',
    ]
    for root_id in plcfg['roots']:
        cmd += ['--root', root_id]
    if plcfg.get('early_security_init'):
        cmd += ['--early-security-init', plcfg['early_security_init']]
    if fileset_map is not None:
        cmd += ['--fileset-map', str(fileset_map)]
    if fileset_reference is not None:
        cmd += ['--fileset-reference', str(fileset_reference)]
    if allow_missing:
        cmd.append('--allow-missing')
    cmd += ['--output', str(output_path)]
    return cmd


def _write_sha256sums(directory: Path, files: list[Path]) -> Path:
    lines: list[str] = []
    for path in sorted(set(files), key=lambda p: p.name):
        if path.is_file() and path.name != 'SHA256SUMS.txt':
            lines.append(f'{sha256_file(path)}  {path.name}')
    sums_path = directory / 'SHA256SUMS.txt'
    sums_path.write_text('\n'.join(lines) + ('\n' if lines else ''), encoding='utf-8')
    return sums_path


def run_prelink(
    kernel_path: Path,
    apple_kc_path: Path,
    work_dir: Path,
    out_path: Path,
    *,
    archives_dir: Path | None = None,
    toolchain: Path | None = None,
    allow_missing: bool = False,
    fileset_map: Path | None = None,
    fileset_reference: Path | None = None,
    compress_lzfse: bool = False,
    package_im4p: bool = False,
    skip_fetch: bool = False,
    enforce_layout_gates: bool = False,
    dry_run: bool = False,
) -> dict[str, Any]:
    """Validate Apple base kernelcache pin, apply XnuPrelink.patch, prelink & optionally package LZFSE/IM4P."""
    alock = load_toml(APPLE_LOCK)['source']['26C5035r']
    plcfg = load_toml(PRELINK_CONFIG)
    dlock = load_toml(DRIVERS_LOCK)['kits']['XnuPrelink']

    expected_kc_sha = alock['kernelcache_decompressed_sha256']
    if plcfg['prelink']['kernelcache_sha256'] != expected_kc_sha:
        raise ValueError(
            f'Lock mismatch: apple.lock.toml ({expected_kc_sha}) != prelink-26C5035r.toml ({plcfg["prelink"]["kernelcache_sha256"]})'
        )

    if not apple_kc_path.is_file():
        raise FileNotFoundError(f'Apple base kernelcache not found: {apple_kc_path}')
    if not kernel_path.is_file():
        raise FileNotFoundError(f'Standalone XNU kernel not found: {kernel_path}')

    # 1. Verify Apple base kernelcache SHA-256 against pins/apple.lock.toml (fail-closed!)
    if dry_run and apple_kc_path.read_bytes()[:1] == b'\x30':
        # In dry-run mode on an IM4P container without lzfse installed, hash the input directly only if raw Mach-O;
        # attempt unwrap/decompress so wrong SHA-256 is always caught.
        decompressed_kc, kc_format = _decompress_apple_kernelcache_if_needed(apple_kc_path, work_dir, toolchain)
    else:
        decompressed_kc, kc_format = _decompress_apple_kernelcache_if_needed(apple_kc_path, work_dir, toolchain)

    actual_kc_sha = sha256_file(decompressed_kc)
    if actual_kc_sha != expected_kc_sha:
        raise ValueError(
            f'Apple base kernelcache SHA-256 mismatch: got {actual_kc_sha}, '
            f'expected {expected_kc_sha} (pins/apple.lock.toml 26C5035r / {alock["kernelcache_member"]})'
        )

    # 2. Validate standalone kernel Mach-O & layout gates
    kernel_check = verify_macho_path(kernel_path, require_arm64e=True, check_data_budget=True)
    if not kernel_check['ok'] and (enforce_layout_gates or not kernel_check.get('arm64e')):
        raise ValueError(f'Standalone kernel validation failed ({kernel_path}): {kernel_check["errors"]}')

    # 3. Audit static driver archives if --archives-dir is provided
    archive_reports: list[dict[str, Any]] = []
    if archives_dir is not None:
        if not archives_dir.is_dir():
            raise FileNotFoundError(f'Archives directory not found: {archives_dir}')
        for ar_path in sorted(archives_dir.glob('*.a')):
            ar_check = verify_macho_path(ar_path, require_arm64e=True, check_data_budget=False)
            if not ar_check['ok']:
                raise ValueError(f'Invalid driver archive {ar_path}: {ar_check["errors"]}')
            archive_reports.append({
                'archive': ar_path.name,
                'bytes': ar_check['bytes'],
                'sha256': ar_check['sha256'],
                'member_count': ar_check['member_count'],
                'ok': True,
            })

    # 4. Stage & patch pinned XnuPrelink
    xnu_prelink_dir = work_dir / 'upstream/XnuPrelink'
    patch_path = ROOT / dlock['patch']
    patch_status = 'dry-run-planned'
    if not dry_run:
        if not skip_fetch:
            fetch_pinned(xnu_prelink_dir, dlock['url'], dlock['commit'])
        if not (xnu_prelink_dir / 'emit_prelink.py').is_file():
            raise FileNotFoundError(f'XnuPrelink emit_prelink.py missing under {xnu_prelink_dir}')
        patch_status = apply_patch_idempotent(xnu_prelink_dir, patch_path)

    emit_cmd = build_emit_prelink_command(
        xnu_prelink_dir,
        kernel_path,
        decompressed_kc,
        out_path,
        allow_missing=allow_missing,
        fileset_map=fileset_map,
        fileset_reference=fileset_reference,
    )

    out_path.parent.mkdir(parents=True, exist_ok=True)
    produced_files: list[Path] = []
    packaging_report: dict[str, Any] = {'lzfse': None, 'im4p': None}
    emit_report_data: dict[str, Any] | None = None
    output_verify: dict[str, Any] | None = None

    if not dry_run:
        saved_map = fileset_map or out_path.with_suffix('.map.json')
        with tempfile.TemporaryDirectory(dir=out_path.parent, prefix='.prelink-') as tmp:
            candidate = Path(tmp) / out_path.name
            candidate_map = candidate.with_suffix('.map.json')
            if fileset_map is None and saved_map.is_file():
                shutil.copy2(saved_map, candidate_map)
            cand_cmd = build_emit_prelink_command(
                xnu_prelink_dir,
                kernel_path,
                decompressed_kc,
                candidate,
                allow_missing=allow_missing,
                fileset_map=fileset_map,
                fileset_reference=fileset_reference,
            )
            run_cmd(cand_cmd, cwd=work_dir)
            if not candidate.is_file():
                raise RuntimeError('emit_prelink.py finished without writing candidate Mach-O')
            if fileset_map is None and candidate_map.is_file():
                os.replace(candidate_map, saved_map)
            cand_json = candidate.with_suffix('.json')
            if cand_json.is_file():
                emit_report_data = json.loads(cand_json.read_text(encoding='utf-8'))
            os.replace(candidate, out_path)

        output_verify = verify_macho_path(out_path, require_arm64e=True, check_data_budget=False)
        if not output_verify['ok']:
            raise RuntimeError(f'Prelinked output failed Mach-O structural validation: {output_verify["errors"]}')
        produced_files.append(out_path)

        lzfse_path: Path | None = None
        if compress_lzfse or package_im4p:
            lzfse_cmd = _find_lzfse_tool(toolchain)
            lzfse_path = out_path.with_suffix(out_path.suffix + '.lzfse')
            run_cmd([*lzfse_cmd, '-encode', '-i', out_path, '-o', lzfse_path])
            lzfse_check = verify_macho_path(lzfse_path)
            if not lzfse_check['ok']:
                raise RuntimeError(f'LZFSE output validation failed: {lzfse_check["errors"]}')
            packaging_report['lzfse'] = {
                'path': str(lzfse_path),
                'bytes': lzfse_check['bytes'],
                'sha256': lzfse_check['sha256'],
                'ok': True,
            }
            produced_files.append(lzfse_path)

        if package_im4p:
            im4p_payload = lzfse_path.read_bytes() if lzfse_path is not None else out_path.read_bytes()
            im4p_bytes = encode_im4p(im4p_payload, fourcc='krnl', description=f'UniXNU-liuqin-{alock["build"]}')
            im4p_path = out_path.with_suffix(out_path.suffix + '.im4p')
            im4p_path.write_bytes(im4p_bytes)
            im4p_check = verify_macho_path(im4p_path)
            if not im4p_check['ok']:
                raise RuntimeError(f'IM4P output validation failed: {im4p_check["errors"]}')
            packaging_report['im4p'] = {
                'path': str(im4p_path),
                'bytes': im4p_check['bytes'],
                'sha256': im4p_check['sha256'],
                'fourcc': im4p_check['fourcc'],
                'payload_format': im4p_check['payload']['format'],
                'ok': True,
            }
            produced_files.append(im4p_path)
    else:
        if compress_lzfse or package_im4p:
            packaging_report['lzfse'] = {'planned_output': str(out_path.with_suffix(out_path.suffix + '.lzfse'))}
        if package_im4p:
            packaging_report['im4p'] = {'planned_output': str(out_path.with_suffix(out_path.suffix + '.im4p'))}

    report: dict[str, Any] = {
        'schema_version': 1,
        'dry_run': dry_run,
        'build': alock['build'],
        'kernel': {
            'path': str(kernel_path),
            'sha256': kernel_check.get('sha256'),
            'bytes': kernel_check.get('bytes'),
            'verify_macho_ok': kernel_check['ok'],
            'layout_gates': kernel_check.get('layout_gates', {}),
        },
        'apple_kernelcache': {
            'input_path': str(apple_kc_path),
            'input_format': kc_format,
            'decompressed_path': str(decompressed_kc),
            'sha256': actual_kc_sha,
            'expected_sha256': expected_kc_sha,
            'pin_verified': True,
        },
        'xnu_prelink': {
            'url': dlock['url'],
            'commit': dlock['commit'],
            'patch': dlock['patch'],
            'patch_sha256': sha256_file(patch_path),
            'patch_status': patch_status,
            'command': emit_cmd,
        },
        'archives': archive_reports,
        'output': {
            'path': str(out_path),
            'verify_macho': output_verify,
            'packaging': packaging_report,
        },
        'emit_prelink_report': emit_report_data,
    }

    report_path = out_path.parent / 'prelink-report.json'
    report_path.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    produced_files.append(report_path)
    sums_path = _write_sha256sums(out_path.parent, produced_files)
    report['report_path'] = str(report_path)
    report['sha256sums_path'] = str(sums_path)
    return report


# ---------------------------------------------------------------------------
# CLI entrypoint
# ---------------------------------------------------------------------------

def cmd_inventory(args: argparse.Namespace) -> int:
    plan = build_inventory()
    text = json.dumps(plan, indent=2, sort_keys=True) + '\n'
    if args.out is not None:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(text, encoding='utf-8')
        s = plan['summary']
        print(
            f'Wrote {args.out}: {plan["base_kernel"]["patch_count"]} XNU patches, '
            f'{s["local_archives_count"]} local archives, '
            f'{s["upstream_repositories_count"]} pinned upstream repos, '
            f'{plan["symbol_contracts"]["checked_symbols"]} symbol contracts '
            f'(ok={s["ok"]})',
            flush=True,
        )
    else:
        sys.stdout.write(text)
    if args.strict and not plan['summary']['ok']:
        print('FAIL: prelink inventory validation failed', file=sys.stderr)
        return 1
    return 0


def cmd_compile_core(args: argparse.Namespace) -> int:
    report = compile_core_stack(
        args.work_dir,
        args.out_dir,
        args.toolchain,
        jobs=args.jobs,
        display_abi_json=args.display_abi_json,
        fetch_only=args.fetch_only,
        dry_run=args.dry_run,
    )
    if args.dry_run:
        print(f'DRY-RUN: planned {len(report["planned_archives"])} core archives into {args.out_dir}')
    elif args.fetch_only:
        print(f'FETCH-ONLY: staged {len(report["staged_repositories"])} pinned upstream repos under {args.work_dir}')
    return 0


def cmd_prelink(args: argparse.Namespace) -> int:
    report = run_prelink(
        args.kernel,
        args.apple_kernelcache,
        args.work_dir,
        args.out,
        archives_dir=args.archives_dir,
        toolchain=args.toolchain,
        allow_missing=args.allow_missing,
        fileset_map=args.fileset_map,
        fileset_reference=args.fileset_reference,
        compress_lzfse=args.compress_lzfse,
        package_im4p=args.package_im4p,
        skip_fetch=args.skip_fetch,
        enforce_layout_gates=args.enforce_layout_gates,
        dry_run=args.dry_run,
    )
    mode = 'DRY-RUN' if args.dry_run else 'PASS'
    print(
        f'{mode}: Apple 26C5035r kernelcache pin verified; report={report["report_path"]} '
        f'sums={report["sha256sums_path"]}',
        flush=True,
    )
    return 0


def cmd_verify_macho(args: argparse.Namespace) -> int:
    result = verify_macho_path(
        args.file,
        require_arm64e=not args.allow_plain_arm64,
        check_data_budget=not args.no_data_budget,
    )
    if args.json:
        print(json.dumps(result, indent=2, sort_keys=True))
    else:
        status = 'PASS' if result['ok'] else 'FAIL'
        print(f'{status}: {result["file"]} format={result["format"]} bytes={result.get("bytes", 0)}')
        for err in result.get('errors', []):
            print(f'  ERROR: {err}', file=sys.stderr)
    return 0 if result['ok'] else 1


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(prog='prelink.py', description=__doc__)
    sub = ap.add_subparsers(dest='cmd', required=True)

    p_inv = sub.add_parser('inventory', help='Build deterministic prelink dependency graph & audit symbol contracts')
    p_inv.add_argument('--out', type=Path, default=None, help='Write JSON plan to path (stdout if omitted)')
    p_inv.add_argument('--strict', action='store_true', help='Exit non-zero if any source, patch, or symbol contract fails')
    p_inv.set_defaults(func=cmd_inventory)

    p_cc = sub.add_parser('compile-core', help='Fetch/patch upstream stack & compile display, storage, and core archives')
    p_cc.add_argument('--work-dir', type=Path, default=Path(tempfile.gettempdir()) / 'liuqin-xnu-build')
    p_cc.add_argument('--out-dir', type=Path, default=ROOT / 'out/kernel')
    p_cc.add_argument('--toolchain', type=Path, default=Path(os.environ.get('UNIXNU_TOOLCHAIN', '/opt/apple-toolchain')))
    p_cc.add_argument('-j', '--jobs', type=int, default=os.cpu_count() or 4)
    p_cc.add_argument('--display-abi-json', type=Path, default=None, help='Optional 26C5035r legacy-display ABI JSON')
    p_cc.add_argument('--fetch-only', action='store_true', help='Only fetch and patch pinned upstream repos')
    p_cc.add_argument('--dry-run', action='store_true', help='Write compile plan without fetching or invoking compiler')
    p_cc.set_defaults(func=cmd_compile_core)

    p_pl = sub.add_parser('prelink', help='Validate Apple 26C5035r kernelcache, run XnuPrelink, and package outputs')
    p_pl.add_argument('--kernel', type=Path, required=True, help='Standalone arm64e kernel.development.arm64e')
    p_pl.add_argument('--apple-kernelcache', type=Path, required=True, help='User-provided Apple 26C5035r kernelcache')
    p_pl.add_argument('--archives-dir', type=Path, default=None, help='Optional directory of compiled arm64e *.a archives')
    p_pl.add_argument('--work-dir', type=Path, default=ROOT / 'out/prelink-work')
    p_pl.add_argument('--out', type=Path, required=True, help='Output prelinked kernel.macho path')
    p_pl.add_argument('--toolchain', type=Path, default=Path(os.environ.get('UNIXNU_TOOLCHAIN', '/opt/apple-toolchain')))
    p_pl.add_argument('--fileset-map', type=Path, default=None, help='Optional cached XnuPrelink fileset map JSON')
    p_pl.add_argument('--fileset-reference', type=Path, default=None, help='Optional symbol-bearing reference kernel')
    p_pl.add_argument('--allow-missing', action='store_true', help='Pass --allow-missing to XnuPrelink emit_prelink.py')
    p_pl.add_argument('--compress-lzfse', action='store_true', help='Also emit LZFSE-compressed kernelcache (.lzfse)')
    p_pl.add_argument('--package-im4p', action='store_true', help='Also wrap LZFSE payload in ASN.1 DER IM4P (.im4p)')
    p_pl.add_argument('--skip-fetch', action='store_true', help='Use pre-staged XnuPrelink under --work-dir')
    p_pl.add_argument('--enforce-layout-gates', action='store_true', help='Fail if standalone __TEXT/__DATA exceed caps')
    p_pl.add_argument('--dry-run', action='store_true', help='Verify inputs & build command without executing XnuPrelink')
    p_pl.set_defaults(func=cmd_prelink)

    p_vm = sub.add_parser('verify-macho', help='Validate 64-bit arm64e Mach-O, !<arch>, FAT, IM4P, or LZFSE artifact')
    p_vm.add_argument('--file', type=Path, required=True, help='Path to binary/archive/container artifact')
    p_vm.add_argument('--allow-plain-arm64', action='store_true', help='Permit CPU_SUBTYPE_ARM64_ALL in addition to ARM64E')
    p_vm.add_argument('--no-data-budget', action='store_true', help='Skip standalone __TEXT/__DATA size budget gate')
    p_vm.add_argument('--json', action='store_true', help='Emit machine-readable JSON report')
    p_vm.set_defaults(func=cmd_verify_macho)

    return ap


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        return args.func(args)
    except (FileNotFoundError, ValueError, RuntimeError, subprocess.CalledProcessError) as exc:
        print(f'FAIL: {exc}', file=sys.stderr)
        return 1


if __name__ == '__main__':
    raise SystemExit(main())
